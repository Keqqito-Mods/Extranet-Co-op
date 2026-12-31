#include "PortBorrow.hpp"
#include "PortPad.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <map>
#include <vector>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Util/KeyNames.hpp"
#include "Util/Validation.hpp"
#include "GameState.hpp"
#include "Gamepad.hpp"
#include "PortGame.hpp"
#include "PortSquad.hpp"
#include "PortTalk.hpp"
#include "PortWorld.hpp"

namespace ME3Coop {

using namespace Sdk;

namespace {
constexpr const char* kHiddenUse = "hidden by the story";
constexpr double kCheckMs = 250.0;
constexpr double kLendAfterMs = 500.0;          // a use must last this long (one-frame ops don't count)
constexpr double kLendSceneAfterMs = 1500.0;
#if ME_GAME == 2
constexpr double kLendHiddenAfterMs = 2500.0;   // v0.21.209: hidden and nothing else (see Tick)
#endif
constexpr double kReturnAfterMs = 2000.0;       // nothing needs it and normal play for this long
// v0.21.272 (DECISIONS 27 Dec; 004200 to 004367: 2.2 s from the scene's end to the return, the client's part 0 to 26 ms): after a scene or a talk
// this long. All 22 scenes that followed another within 3 s did so over a map change, where the host has no player or squadmate in between
constexpr double kReturnAfterSceneMs = 500.0;
// v0.21.277 (me2-qa F4414-1, 004414: Legion back for 0.9 s between a scene and the talk 0.85 s behind it, on a black screen): not while the
// host's screen is black, nor for this long after (the scene behind it starts then); kReturnAfterMs at most
constexpr double kAfterBlackMs = 300.0;
constexpr double kLentCheckMs = 100.0;          // while one is lent
constexpr double kAgainWithinMs = 3000.0;       // a use this soon after such a return ...
constexpr double kLendAgainAfterMs = 250.0;     // ... lends after this
constexpr double kGuardAfterControlMs = 500.0;  // the protection goes on this long after the player's first own position
constexpr double kGuardMostMs = 10000.0;        // and never longer than this after the return
constexpr double kLendCapMs = 60000.0;          // longest lend outside a cutscene or conversation (ME3 v0.15.0)
constexpr double kQuietAfterReturnMs = 30000.0; // after the cap or a take-back, no new lend (but scenes)
constexpr double kUseWindowMs = 4000.0;         // H1: "about to talk" counts this long after the host's Use press
constexpr const char* kSceneUse = "cutscene or conversation";

// Ops that use a pawn without moving it: their line plays on the pawn the player controls (ME3 v0.15.0).
const char* NoLendWhy(const char* cls) {
    static const struct { const char* part; const char* why; } kNoLend[] = {
        { "FaceOnlyVO", "a voice line" }, { "AmbientConv", "ambient conversation" }, { "StartConversation", "banter" },
        { "PlayVO", "a voice line" }, { "Bark", "a voice line" }, { "LookAt", "a look-at" }, { "Gesture", "a gesture" },
    };
    for (const auto& k : kNoLend) if (strstr(cls, k.part)) return k.why;
    return nullptr;
}

// A matinee holds a pawn only while it plays it: playing, not paused, not looping (ambient loops), with the pawn (or
// its controller) as a group actor. "" = it doesn't.
std::string MatineeUse(UObject* interp, const std::vector<UObject*>& objs) {
    EngineBridge& eb = EngineBridge::Get();
    if (!IsValidReadPtr(interp, Interp_Flags + 4)) return {};
    const uint32_t f = Field<uint32_t>(interp, Interp_Flags);
    if (!(f & Interp_bIsPlaying) || (f & (Interp_bPaused | Interp_bLooping))) return {};
    auto& groups = Field<TArray<UObject*>>(interp, Interp_GroupInst);
    for (int i = 0; groups.Data && i < std::min(groups.Count, 64); ++i) {
        UObject* gi = groups.Data[i];
        if (!gi || !IsValidReadPtr(gi, InterpGroupInst_GroupActor + 8)) continue;
        UObject* actor = Field<UObject*>(gi, InterpGroupInst_GroupActor);
        if (!actor || std::find(objs.begin(), objs.end(), actor) == objs.end()) continue;
        std::string group;
        if (UObject* g = Field<UObject*>(gi, InterpGroupInst_Group)) group = eb.FNameToString(Field<FNameRaw>(g, InterpGroup_GroupName));
        return "SeqAct_Interp " + eb.NameWithNumber(interp) + (group.empty() ? "" : " (group " + group + ")");
    }
    return {};
}

#if ME_GAME == 1
// v0.21.315 (me1-qa 003740: after Kirrahe's talk the host's Kaidan went back to his action station, whose idle loop always has a
// BioSeqAct_Delay on his controller, so the client got him back only at the 60 s cap): does this op sit in a sequence that also holds
// a BioSeqAct_ActionStation (JUG20_08's ...SequenceReference_12.Sequence_2567: the station, a random Delay, gesture matinees)? That
// is a hub character idling, not the story using it. Found by the stations' parents (SequenceObjects is empty in cooked levels).
bool InIdleStationLoop(UObject* op) {
    EngineBridge& eb = EngineBridge::Get();
    static std::map<UObject*, bool> s_known;
    static uint64_t s_epoch = 0;
    static double s_atMs = 0;
    const double now = EngineBridge::NowMs();
    if (s_epoch != eb.WorldEpoch() || now - s_atMs > 30000.0) { s_known.clear(); s_epoch = eb.WorldEpoch(); s_atMs = now; }
    UObject* seq = Field<UObject*>(op, SeqObj_ParentSequence);
    if (!seq || !eb.IsLiveObject(seq)) return false;
    auto it = s_known.find(seq);
    if (it != s_known.end()) return it->second;
    bool found = false;
    UClass* cls = eb.FindClass("BioSeqAct_ActionStation");
    TArray<UObject*>* objs = eb.GObjects();
    for (int32_t i = 0; cls && objs && !found && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        found = o && eb.IsA(o, cls) && !eb.IsPendingKill(o) && Field<UObject*>(o, SeqObj_ParentSequence) == seq;
    }
    s_known[seq] = found;
    return found;
}
#endif

std::string ShortName(uint8_t id) {
    const PortGame::SquadInfo* info = PortGame::Info(id);
    if (!info) return "Your squadmate";
    std::string n = info->name;
    const size_t sp = n.find(' ');
    return sp == std::string::npos ? n : n.substr(0, sp);
}
} // namespace

PortBorrow& PortBorrow::Get() {
    static PortBorrow instance;
    return instance;
}

void PortBorrow::Initialize() {
    NetManager& net = NetManager::Get();
    net.RegisterHandler(PacketType::StoryBorrow, [this](uint8_t, const uint8_t* d, size_t) {
        StoryBorrowPacket p; memcpy(&p, d, sizeof(p));
        HandleStoryBorrow(p);
    });
    net.RegisterHandler(PacketType::StoryTakeBack, [this](uint8_t slot, const uint8_t*, size_t) { HandleTakeBack(slot); });
}

void PortBorrow::GuardOff(uint8_t slot, const char* why) {
    Guard& g = m_guard[slot];
    if (g.on) {
        // always called (me1-code: ME1's pawns drop out of our own list while still loaded, 001436); it checks the pawn itself
        const bool off = PortGame::SetNoDamage(g.pawn, false);
        char line[200];
        snprintf(line, sizeof(line), "PortBorrow: Player %d's squadmate is no longer protected (%s%s)", slot + 1, why, off ? "" : "; the pawn is gone");
        std::string text = line;
        if (g.returnedMs > 0) text += ", " + std::to_string(static_cast<int>(EngineBridge::NowMs() - g.returnedMs)) + " ms after its return";
        Log(text);
    }
    g = Guard{};
}

// Host, every frame. The game itself blocks damage while the host is in a cutscene; the hits came in talks and between the scene's end and the
// player's control (the user, 27 Dec).
bool g_lendGuard = true;   // v0.21.274: probe lendguard 0|1
void PortBorrow::GuardTick(double now) {
    if (!g_lendGuard) { for (uint8_t s = 1; s < kMaxPlayers; ++s) GuardOff(s, "switched off"); return; }
    EngineBridge& eb = EngineBridge::Get();
    PortSquad& squad = PortSquad::Get();
    for (uint8_t s = 1; s < kMaxPlayers; ++s) {
        Guard& g = m_guard[s];
        const bool lent = m_lend[s].active;
        if (!lent && !g.on) continue;
        const bool claimed = NetManager::Get().IsSlotReady(s) && squad.ClaimOf(s);
        APawn* p = claimed ? squad.FindCompanion(squad.ClaimOf(s)) : nullptr;   // none for a moment: a hidden room; the protection stays
        if (g.on && (!claimed || (p && p != g.pawn))) { GuardOff(s, "the player left or has another squadmate"); if (!lent) continue; }
        if (g.on && p && eb.IsDownOrDead(p)) { GuardOff(s, "it is down"); continue; }
        if (lent) {
            g.returnedMs = g.controlMs = 0;
            if (g.on || !p || now < g.retryMs || eb.IsDownOrDead(p)) continue;
            g.retryMs = now + 1000.0;
            if (!PortGame::SetNoDamage(p, true)) continue;
            g.on = true;
            g.pawn = p;
            Log("PortBorrow: Player " + std::to_string(s + 1) + "'s " + eb.NameWithNumber(p) + " is protected from damage while it is lent");
            continue;
        }
        if (g.returnedMs <= 0) g.returnedMs = now;
        if (g.controlMs <= 0 && squad.LastRemoteMs(s) > 0) g.controlMs = now;
        if (g.controlMs > 0 && now - g.controlMs >= kGuardAfterControlMs) GuardOff(s, "its player has control");
        else if (now - g.returnedMs >= kGuardMostMs) GuardOff(s, "no position from its player for 10 s");
    }
}

void PortBorrow::OnSessionEnded() {
    for (uint8_t s = 1; s < kMaxPlayers; ++s) GuardOff(s, "session ended");
    for (double& t : m_returnedMs) t = 0;
    for (Lend& l : m_lend) l = Lend{};
    m_logged.clear();
    if (m_mineLent) PortSquad::Get().EndLentPuppet("session ended");
    m_mineLent = false;
    m_mineReason.clear();
}

// "" = nothing needs the pawn. detailed = every use (ProbeStory) instead of the first. Ops that don't move the pawn
// don't count; with `ignored`, what was skipped is listed there.
std::string PortBorrow::StoryUseOf(APawn* pawn, bool withScene, bool* sceneOnly, bool detailed, std::string* ignored) const {
    const bool hub = !EngineBridge::Get().InMission();   // R3: a hub's parked (hidden) crew member isn't a story use
    EngineBridge& eb = EngineBridge::Get();
    if (sceneOnly) *sceneOnly = false;
    if (!pawn) return {};
    std::string out;
    auto add = [&](const std::string& s) { out += (out.empty() ? "" : "; ") + s; };
    auto skip = [&](const std::string& s) { if (ignored && ignored->find(s) == std::string::npos) *ignored += (ignored->empty() ? "" : "; ") + s; };
    // ME1 v0.21.8 (ME1 QA 001366: in the Mako the client's Wrex was lent as "hidden by the story", and its gunner seat key did
    // nothing for 60 s): while the host's pawn is a vehicle, its squad rides hidden in it; that is no story use
    APawn* hostPawn = eb.PlayerPawn();
    const bool riding = hostPawn && eb.IsA(hostPawn, "Vehicle");
    if (!hub && !riding && (Field<uint32_t>(pawn, Actor_HiddenFlags) & Actor_bHidden)) {
        add(kHiddenUse);
        if (!detailed) return out;
    }
    std::vector<UObject*> objs{ pawn };
    if (AController* c = eb.ControllerOf(pawn)) objs.push_back(c);
    for (UObject* o : objs) {
        auto& la = Field<TArray<UObject*>>(o, Actor_LatentActions);
        for (int i = 0; la.Data && i < la.Count && i < 16; ++i) {
            UObject* act = la.Data[i];
            if (!act || !eb.IsLiveObject(act) || eb.IsPendingKill(act)) continue;
            const char* cls = eb.Name(eb.ClassOf(act));
            if (const char* why = NoLendWhy(cls)) { skip(std::string(cls) + " (" + why + ")"); continue; }
#if ME_GAME == 1
            if (hub && InIdleStationLoop(act)) { skip(std::string(cls) + " (its idle loop in an action station)"); continue; }   // v0.21.315
#endif
            std::string use = cls;
            if (eb.IsA(act, "SeqAct_Interp")) {
                use = MatineeUse(act, objs);
                if (use.empty()) { skip("SeqAct_Interp " + eb.NameWithNumber(act) + " (not playing this pawn)"); continue; }
            }
            add("Kismet: " + use + (o == pawn ? "" : " (controller)"));
            if (!detailed) return out;
        }
    }
    if (withScene && out.empty() && HostInScene()) {
        if (sceneOnly) *sceneOnly = true;
        add(kSceneUse);
    }
    return out;
}

bool PortBorrow::HostSceneWith(APawn* pawn) const {
    PortGame::ConvState c;
    // ME2 v0.21.40 (me2-qa 001969: Garrus stayed lent ("needed by the story") through the host's ambient 494 in BlbGtl's hub room):
    // an ambient conversation (ME2 m_bAmbient; ME1 never sets it) doesn't need the squadmate
    if (!pawn || !PortGame::ReadConversation(c) || !c.active || c.ended || c.ambient) return false;
    return c.owner == pawn || c.speaker == pawn || c.listener == pawn;
}

bool PortBorrow::HostInScene() const {
    const int mode = EngineBridge::Get().CurrentGameMode();
    return PortGame::IsCinematicMode(mode) || PortGame::IsConversationMode(mode);
}

void PortBorrow::SetLend(uint8_t slot, bool on, const std::string& reason) {
    if (slot == 0 || slot >= kMaxPlayers) return;
    PortSquad& squad = PortSquad::Get();
    Lend& l = m_lend[slot];
    const double now = EngineBridge::NowMs();
    const uint8_t id = squad.ClaimOf(slot);
    const std::string name = ShortName(id);
    if (on) {
        l.active = true;
        l.reason = reason;
        l.sinceMs = now;
        l.clearSinceMs = 0;
        squad.ResetRemote(slot);      // the client's transforms stop counting; PortSquad gives the pawn its AI back
        Log("PortBorrow: the story borrows Player " + std::to_string(slot + 1) + "'s " + name + " (" + reason + ")");
#if ME_GAME == 2
        // v0.19.95 (3 Nov A5: during the host's talk with a client's Legion, Legion was invisible on the host or stood at the
        // client's spot): a hub talk doesn't place its squadmate, so the host's copy stayed wherever the client had walked it.
        // It goes back to its own station (where it stood when the player first took it) for the talk.
        EngineBridge& eb = EngineBridge::Get();
        APawn* p = squad.FindCompanion(id);
        FVector home;
        int32_t yaw = 0;
        if (!eb.InMission() && NetManager::Get().IsHost() && p && squad.IsLivePawn(p) && squad.HomeSpot(p, home, yaw)) {
            const float d = (eb.Location(p) - home).Size();
            if (d > 100.0f) {
                Parms::SetLocation sl{ { home.X, home.Y, home.Z }, 0 };
                eb.Call(p, "SetLocation", "Actor", &sl);
                Parms::SetRotation sr{ { 0, yaw, 0 }, 0 };
                eb.Call(p, "SetRotation", "Actor", &sr);
                char line[96];
                snprintf(line, sizeof(line), " (%.0f units from where Player %d left it): ", d, slot + 1);
                Log("PortBorrow: " + name + " back at its own spot for the host's talk" + line + (sl.ReturnValue ? "OK" : "SetLocation refused"));
            }
        }
#endif
    } else {
        Log("PortBorrow: " + name + " returned to Player " + std::to_string(slot + 1) + " (" + reason + ", lent " +
            std::to_string(static_cast<int>((now - l.sinceMs) / 1000.0)) + " s)");
        const double quiet = l.quietUntilMs;
        l = Lend{};
        l.quietUntilMs = quiet;
        squad.ResetRemote(slot);
    }
    StoryBorrowPacket p{};
    p.slot = slot;
    p.active = on ? 1 : 0;
    p.squadmate = static_cast<SquadmateID>(id);
    CopyToField(p.reason, reason);
    NetManager::Get().Broadcast(CH_LOBBY, p, true);
}

#if ME_GAME == 2
static bool s_backAfterJoker = false;   // v0.21.287 (me2-qa RUNT2 000119): given back while the host still plays Joker; said once we play it again
#endif
void PortBorrow::Tick() {
    NetManager& net = NetManager::Get();
    if (!net.IsActive() || !EngineBridge::Get().InGame()) return;
#if ME_GAME == 2
    if (s_backAfterJoker && net.IsClient() && !PortSquad::Get().HostPlaysJoker() && PortSquad::Get().PossessedPawn()) {   // v0.21.287
        s_backAfterJoker = false;
        GameState::Get().SetStatus(ShortName(PortSquad::Get().ClaimOf(net.MySlot())) + " is yours again.");
    }
#endif
    if (!net.IsHost()) return;
    // H1 (WORKLIST_2026-10-22b): the host's Use press, polled every frame (exec input never reaches ProcessEvent).
    const CoopSettings& c = GameState::Get().Settings();
    uint32_t key = c.keyUse.load();
    if (key == kKeyFollowGame) key = PortGame::DefaultUseKey();
    const bool down = Gamepad::KeyDown(key) || PortPad::Single(c.padUse.load());
    if (down && !m_hostUseDown) m_hostUseMs = EngineBridge::NowMs();
    m_hostUseDown = down;
    HostTick(EngineBridge::NowMs());
}

void PortBorrow::HostTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    PortSquad& squad = PortSquad::Get();
    if (eb.WorldEpoch() != m_epoch) {
        m_epoch = eb.WorldEpoch();
        for (uint8_t s = 1; s < kMaxPlayers; ++s) {
            if (m_lend[s].active && net.IsSlotReady(s)) SetLend(s, false, "new area");
            m_lend[s] = Lend{};
            m_guard[s] = Guard{};   // v0.21.272: that world's pawn is gone, its protection with it
            m_returnedMs[s] = 0;
        }
        m_pauseLogs = 0;
        m_logged.clear();
    }
    const bool enabled = GameState::Get().Settings().storyBorrow.load();
    for (uint8_t s = 1; s < kMaxPlayers; ++s) {
        Lend& l = m_lend[s];
        if (!squad.ClaimOf(s) || !net.IsSlotReady(s)) {
            if (l.active && net.IsSlotReady(s)) SetLend(s, false, "claim released");
            l = Lend{};
            continue;
        }
        if (l.active && l.forcedUntilMs > 0) {   // probe `cooptest lend`
            if (now >= l.forcedUntilMs) SetLend(s, false, "probe time is up");
            continue;
        }
        if (!enabled && l.active) SetLend(s, false, "setting turned off");
    }
    SendLentTransforms(now);
    GuardTick(now);   // v0.21.272
    if (!enabled || now < m_nextCheckMs) return;
    bool anyLent = false;
    for (const Lend& l : m_lend) anyLent = anyLent || l.active;
    m_nextCheckMs = now + (anyLent ? kLentCheckMs : kCheckMs);
    if (!eb.WorldSettled()) return;
    // R3 (WORKLIST_2026-10-20): in hubs (ME2's Normandy) a client plays the real squadmate, so the host talking to it
    // (loyalty talks, romance, after-mission chats) or a hub script using it borrows it too; but only scenes with that
    // squadmate count there, not every conversation of the host's.
    const bool hub = !eb.InMission();
    for (uint8_t s = 1; s < kMaxPlayers; ++s) {
        Lend& l = m_lend[s];
        if (!squad.ClaimOf(s) || !net.IsSlotReady(s) || l.forcedUntilMs > 0) continue;
        APawn* p = squad.FindCompanion(squad.ClaimOf(s));
#if ME_GAME == 1
        // v0.21.425 (E429-1, me1-qa RUNT2 000429: Noveria's debriefing lent Tali, the level hid her as that talk ended, and a hidden body nobody
        // plays isn't found: no return and no cap ever came, and her player stood on the ship as Shepard). Only on the Normandy, and only once
        // the host has been in play for 4 s on end (a debriefing goes from talk to talk and through black screens)
        if (!p && hub && l.active && eb.StreamingLevelState("BIOA_NOR10_04A_DSG") >= 0) {
            PortGame::ConvState gc;
            const bool talking = PortGame::ReadConversation(gc) && gc.active && !gc.ended;
            if (talking || HostInScene() || PortWorld::Get().BlackScreenUp() || !eb.PC() || !eb.PlayerPawn()) l.goneSinceMs = 0;
            else if (l.goneSinceMs <= 0) l.goneSinceMs = now;
            else if (now - l.goneSinceMs >= 4000.0) {
                SetLend(s, false, "the scene is over and the level has hidden it");
                squad.SeekHomeRoom(s);
            }
        } else l.goneSinceMs = 0;
#endif
        if (!p) continue;
        if (eb.IsDownOrDead(p)) {
            // v0.21.274 (F4382-1): down while lent: back to its player, who sees that it is down and waits for a revive
            // (the same scenes as inScene below; me1-code: the Mako's section, and the lending talk whoever speaks in it)
            PortGame::ConvState dc;
            const bool talkOn = hub && l.talkResRef && PortGame::ReadConversation(dc) && dc.active && !dc.ended && !dc.ambient && dc.resRef == l.talkResRef;
            const bool busy = !l.active || !eb.PC() || !eb.PlayerPawn() ||
                              (hub ? (HostSceneWith(p) || talkOn) : (HostInScene() || (squad.HostSpecialMode() != 0 && !PortGame::OnFootInSpecial(s))));
            if (busy) l.downSinceMs = 0;
            else if (l.downSinceMs <= 0) l.downSinceMs = now;
            else if (now - l.downSinceMs >= kReturnAfterSceneMs) SetLend(s, false, "it is down and can be revived");
            continue;
        }
        l.downSinceMs = 0;
        bool sceneOnly = false;
        std::string ignored;
        std::string use = StoryUseOf(p, !hub, &sceneOnly, false, &ignored);
        if (hub && use.empty() && HostSceneWith(p)) { use = "the host's conversation with it"; sceneOnly = true; }
        // R3: a puppet's AI is off and the game talks to a squadmate through its AI controller; so the host pressing Use
        // on it (selected, within 400 units, standing still) lends it first, and the Use that follows reaches its AI.
        // H1 (WORKLIST_2026-10-22b): only within 4 s of the host's Use press; standing by it alone (at a claim, after
        // Goodbye) lent it with no talk.
        APawn* host = eb.PlayerPawn();
        if (hub && use.empty() && host && now - m_hostUseMs <= kUseWindowMs && PortGame::SelectionTarget() == p &&
            (eb.Location(host) - eb.Location(p)).Size() < 400.0f && eb.Velocity(host).Size() < 60.0f)
            use = "the host is about to talk to it";
        if (!use.empty() && !sceneOnly) {
            const std::string cls = use.rfind("Kismet: ", 0) == 0 ? use.substr(8) : use;
            if (m_logged.size() < 200 && m_logged.insert(cls).second)
                Log("PortBorrow: story use seen on " + eb.NameWithNumber(p) + ": " + use + (l.active ? " (already lent)" : ""));
        }
        if (!ignored.empty() && m_logged.size() < 200 && m_logged.insert("ignored: " + ignored).second)
            Log("PortBorrow: not lending " + eb.NameWithNumber(p) + " for " + ignored + "; Player " + std::to_string(s + 1) + " keeps control");
        // v0.21.287 (people session 19 Dec, #8: the post-beacon talk 303 lent Ashley, then gave her back whenever a node went to
        // another speaker for 2 s, five times in 90 s; each give-back dropped the host's picks on that player's screen, whose copy
        // stayed at entry 0 and soft-locked): a lend for a hub talk lasts while that talk runs, whoever speaks now
        bool talkGoesOn = false;
        if (hub && l.active && l.talkResRef) {
            PortGame::ConvState hc;
            talkGoesOn = PortGame::ReadConversation(hc) && hc.active && !hc.ended && !hc.ambient && hc.resRef == l.talkResRef;
            if (!talkGoesOn) l.talkResRef = 0;
        }
        // v0.21.356 (me1-qa E4108-1, 004108: the landing's movie lent Ashley, and the lend stayed while the host drove, so a player who got
        // out of the Mako had nobody to play): for a player on foot in the host's special section that section is no scene
        const bool inScene = hub ? (HostSceneWith(p) || talkGoesOn)
                                 : (HostInScene() || (squad.HostSpecialMode() != 0 && !PortGame::OnFootInSpecial(s)));
        if (l.active) {
            // Never given back mid-scene. Outside one a lend ends 60 s after the last NEW story use (a Kismet action that
            // never finishes); a matinee that has the pawn now keeps it (ME3 v0.18.0: a chase restarted matinees for minutes).
            if (!use.empty() && use != l.lastUse) { l.lastUse = use; l.freshUseMs = now; }
            const bool matineeNow = use.find("SeqAct_Interp") != std::string::npos;
            // v0.19.8 (WORKLIST_2026-10-26c E1, run 000338: a 4 min hub talk ended in "lent too long" 4 s after Goodbye):
            // a scene or matinee that has the pawn is a use while it lasts, so when it ends the 2 s scene-over return
            // below decides; the cap counts from the end of the last one.
            if (inScene || matineeNow) l.freshUseMs = now;
            const double idleSince = std::max(l.sinceMs, l.freshUseMs);
            if (!inScene && !matineeNow && now - idleSince >= kLendCapMs) {
                Log("PortBorrow: Player " + std::to_string(s + 1) + "'s squadmate was lent " + std::to_string(static_cast<int>(kLendCapMs / 1000)) +
                    " s outside a cutscene with no new story use (" + (use.empty() ? l.reason : use) + "); giving it back");
                l.quietUntilMs = now + kQuietAfterReturnMs;
                SetLend(s, false, "lent too long; yours again");
                continue;
            }
            const bool normalPlay = use.empty() && !inScene;
            if (!normalPlay) {
                if (l.clearSinceMs > 0 && m_pauseLogs < 40 && ++m_pauseLogs)   // v0.21.272: how long uses pause, for the 2 s
                    Log("PortBorrow: Player " + std::to_string(s + 1) + "'s squadmate is needed again after " + std::to_string(static_cast<int>(now - l.clearSinceMs)) +
                        " ms without a use (" + (use.empty() ? std::string("a scene") : use) + "), still lent");
                l.clearSinceMs = 0;
                l.afterScene = hub ? talkGoesOn : inScene;
                continue;
            }
            if (!eb.PC() || !host) { l.clearSinceMs = 0; continue; }   // v0.21.272: the host is leaving the map
            if (l.clearSinceMs == 0) { l.clearSinceMs = now; l.blackMs = 0; }
            if (l.afterScene && PortWorld::Get().BlackScreenUp()) l.blackMs = now;
            const double clearMs = now - l.clearSinceMs;
            const bool black = l.afterScene && l.blackMs > 0 && now - l.blackMs < kAfterBlackMs && clearMs < kReturnAfterMs;
            if (!black && clearMs >= (l.afterScene ? kReturnAfterSceneMs : kReturnAfterMs)) {
                if (l.blackMs > 0 && clearMs >= kReturnAfterSceneMs + 150.0)
                    Log("PortBorrow: the return waited for the black screen, " + std::to_string(static_cast<int>(clearMs)) + " ms after the scene");
                if (l.afterScene) m_returnedMs[s] = now;
                const bool talk = hub && (l.reason.find("conversation") != std::string::npos || l.reason.find("about to talk") != std::string::npos);
                SetLend(s, false, talk ? "the host's conversation with it is over" : "the scene is over");
            }
            continue;
        }
        if (!sceneOnly && now < l.quietUntilMs) { l.candidate.clear(); l.candidateSinceMs = 0; continue; }
        if (use.empty() || squad.HostSpecialMode()) { l.candidate.clear(); l.candidateSinceMs = 0; continue; }
        if (l.candidate.empty() || sceneOnly != l.candidateScene) { l.candidate = use; l.candidateScene = sceneOnly; l.candidateSinceMs = now; }
        double lendAfterMs = sceneOnly ? kLendSceneAfterMs : kLendAfterMs;
#if ME_GAME == 2
        // v0.21.209 (me2-qa 003861, Shadow Broker's boss fight: each entrance of the boss hides the squad for about 2 s with the host in
        // normal play; the player lost its squadmate for 3.5 s in the fight, twice): a squadmate that is only hidden, with no Kismet
        // action on it and no scene at the host, is lent when that lasts
        if (!sceneOnly && use == kHiddenUse && !HostInScene() && StoryUseOf(p, false, nullptr, true, nullptr) == kHiddenUse) lendAfterMs = kLendHiddenAfterMs;
#endif
        // v0.21.272: the return after a scene no longer waits 2 s, so a use right behind it takes the squadmate back quickly (not one that is only hidden)
        const bool again = m_returnedMs[s] > 0 && now - m_returnedMs[s] < kAgainWithinMs && (sceneOnly || use != kHiddenUse);
        if (again) lendAfterMs = kLendAgainAfterMs;
        if (now - l.candidateSinceMs >= lendAfterMs) {
            if (again) Log("PortBorrow: needed again " + std::to_string(static_cast<int>(now - m_returnedMs[s])) + " ms after the return");
            SetLend(s, true, use);
            l.candidate.clear();
            l.talkResRef = 0;
            PortGame::ConvState hc;
            if (hub && use.find("conversation") != std::string::npos && PortGame::ReadConversation(hc) && hc.active && !hc.ended && !hc.ambient)
                l.talkResRef = hc.resRef;   // v0.21.287
        }
    }
}

// A lent squadmate's spot goes out under its player's slot (~30 Hz): that player's copy follows the host's copy.
void PortBorrow::SendLentTransforms(double now) {
    if (now - m_lentSendMs < 33.0) return;
    bool any = false;
    for (uint8_t s = 1; s < kMaxPlayers; ++s) any = any || m_lend[s].active;
    if (!any) return;
    m_lentSendMs = now;
    EngineBridge& eb = EngineBridge::Get();
    for (uint8_t s = 1; s < kMaxPlayers; ++s) {
        if (!m_lend[s].active) continue;
        APawn* pawn = PortSquad::Get().FindCompanion(PortSquad::Get().ClaimOf(s));
        if (!pawn) continue;
        PawnTransformPacket p{};
        p.playerIndex = s;
        p.sequence = ++m_seq;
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

void PortBorrow::HandleStoryBorrow(const StoryBorrowPacket& p) {
    NetManager& net = NetManager::Get();
    if (!net.IsClient() || p.slot == 0 || p.slot >= kMaxPlayers) return;
    PortSquad& squad = PortSquad::Get();
    squad.ResetRemote(p.slot);   // the slot's transforms switch sender (client <-> host): another clock and sequence
    const uint8_t id = static_cast<uint8_t>(p.squadmate) ? static_cast<uint8_t>(p.squadmate) : squad.ClaimOf(p.slot);
    const std::string name = ShortName(id);
    const std::string reason = SafeString(p.reason);
    const bool on = p.active != 0;
    if (p.slot != net.MySlot()) {
        Log("PortBorrow: the host's story " + std::string(on ? "borrows" : "returned") + " Player " + std::to_string(p.slot + 1) +
            "'s " + name + " (" + reason + ")");
        return;
    }
    if (on == m_mineLent) {
        if (on && reason != m_mineReason) {   // the lend goes on for another reason (a new scene)
            m_mineReason = reason;
            GameState::Get().SetStatus(name + ": " + reason);
            Log("PortBorrow: the host keeps our " + name + " (" + reason + ")");
        }
        return;
    }
    m_mineLent = on;
    m_mineReason = reason;
#if ME_GAME == 2
    s_backAfterJoker = !on && squad.HostPlaysJoker();
#endif
    if (on) {
        std::string at;   // v0.21.380 (E4398-1's rows): where our copy of the host's Shepard stands as we take it, and how old his newest message is
        if (APawn* shep = squad.LocalShepard()) {
            const FVector l = EngineBridge::Get().Location(shep);
            const double last = squad.LastRemoteMs(0);
            at = "; the host's Shepard stands at (" + std::to_string(static_cast<int>(l.X)) + ", " + std::to_string(static_cast<int>(l.Y)) + ", " + std::to_string(static_cast<int>(l.Z)) + ") here, " +
                 (last > 0 ? "his newest message " + std::to_string(static_cast<int>(EngineBridge::NowMs() - last)) + " ms old" : std::string("no message yet"));
        }
        Log("PortBorrow: the host's story needs our " + name + " (" + reason + "); watching the host" + at);
        GameState::Get().SetStatus(name + " is needed by the story. You get control back when the scene is over.");
    } else {
        squad.EndLentPuppet("given back");
        PortTalk::Get().DropHostPicks("our squadmate was given back");   // v0.20.51 (the 5 Nov crash at the end of Gianna's talk)
        Log("PortBorrow: the host gave " + name + " back (" + reason + ")");
#if ME_GAME == 2
        if (s_backAfterJoker) { GameState::Get().SetStatus("You get " + name + " back when the host's Joker section is over."); return; }
#endif
        GameState::Get().SetStatus(name + " is yours again.");
    }
}

// v0.19.8 (E3.1): clients no longer ask (no take-back button, as ME3 v0.18.7); the host still answers the packet.
void PortBorrow::HandleTakeBack(uint8_t slot) {
    if (!NetManager::Get().IsHost() || slot == 0 || slot >= kMaxPlayers) return;
    Lend& l = m_lend[slot];
    if (!l.active) { Log("PortBorrow: Player " + std::to_string(slot + 1) + " asked for its squadmate back; it isn't lent"); return; }
    if (HostInScene()) {
        Log("PortBorrow: Player " + std::to_string(slot + 1) + " asked for its squadmate back during a cutscene or conversation; still lent");
        StoryBorrowPacket p{};
        p.slot = slot;
        p.active = 1;
        p.squadmate = static_cast<SquadmateID>(PortSquad::Get().ClaimOf(slot));
        CopyToField(p.reason, "not during a cutscene or conversation");
        NetManager::Get().SendToSlot(slot, CH_LOBBY, p, true);
        return;
    }
    l.quietUntilMs = EngineBridge::NowMs() + kQuietAfterReturnMs;
    SetLend(slot, false, "taken back by its player");
}

void PortBorrow::FillSnapshot(GameSnapshot& s) const {
    s.storyBorrow.clear();
    s.storyHostInScene = false;
    NetManager& net = NetManager::Get();
    if (!net.IsClient() || !m_mineLent) { m_bannerState = 0; return; }
    s.storyHostInScene = PortSquad::Get().HostInCinematic() || PortGame::IsConversationMode(EngineBridge::Get().CurrentGameMode());
    // v0.20.73 (user decision 7 Nov ~10:10, all games: "I'd only want players to see that when they are expecting control and don't
    // have it"): no banner while our own screen shows a scene (a cutscene or a conversation playing here) or the host's cutscene plays,
    // nor in the 5 s after (v0.20.74, ME1 QA 000917: our talk ended 1.6 s before the host's, whose 2 s scene-over return came 3.9 s
    // after ours, so a 3 s quiet flashed the banner 0.87 s). The lend itself is unchanged.
    const double now = EngineBridge::NowMs();
    const int mode = EngineBridge::Get().CurrentGameMode();
    if (PortGame::IsCinematicMode(mode) || PortGame::IsConversationMode(mode) || PortSquad::Get().HostInCinematic()) m_watchedSceneMs = now;
    // v0.19.161 (ME2 QA 001211/001221: the Hammerhead's intro takes our squadmate, and the level hides the squad for the drive): no
    // banner while we drive our own vehicle; we have control
    if (PortGame::IsOwnVehicle(EngineBridge::Get().PlayerPawn())) m_watchedSceneMs = now;
    const int state = now - m_watchedSceneMs < 5000.0 ? 1 : 2;   // 1 hidden (we watch a scene), 2 shown
    if (state != m_bannerState) {
        if (m_bannerLogs < 60 && ++m_bannerLogs)
            Log(state == 1 ? std::string("PortBorrow: story banner hidden: our screen shows a scene (game mode ") + PortGame::ModeName(mode) + ")"
                           : std::string("PortBorrow: story banner shown: our squadmate is lent and no scene plays here"));
        m_bannerState = state;
    }
    if (state == 1) return;
    s.storyBorrow = ShortName(PortSquad::Get().ClaimOf(net.MySlot())) + " is needed by the story";
}

// `cooptest lend <slot> [seconds] [reason]` / `cooptest lend off` (host or sim host): lend a squadmate for a while
// (v0.21.276: 0 seconds = not held: the ordinary rules end it, 2 s without a use, or 0.5 s after it went down)
// without a scene, to check the host side (AI on, transforms out) and, with a real client, its side.
void PortBorrow::ProbeLend(const std::string& args) {
    NetManager& net = NetManager::Get();
    if (!net.IsHost()) { Log("PortBorrow: lend: host only (`sim host 1` on one PC)"); return; }
    if (args == "off" || args.empty()) {
        for (uint8_t s = 1; s < kMaxPlayers; ++s) if (m_lend[s].active) SetLend(s, false, "probe off");
        if (args.empty()) Log("PortBorrow: cooptest lend <slot> [seconds] [reason] | cooptest lend off");
        return;
    }
    char* end = nullptr;
    const long slot = std::strtol(args.c_str(), &end, 10);
    if (slot < 1 || slot >= kMaxPlayers) { Log("PortBorrow: lend: slot 1 or 2"); return; }
    double secs = 15.0;
    std::string rest = end ? std::string(end) : std::string();
    while (!rest.empty() && rest[0] == ' ') rest.erase(0, 1);
    if (!rest.empty() && isdigit(static_cast<unsigned char>(rest[0]))) {
        secs = std::min(strtod(rest.c_str(), &end), 600.0);
        if (secs > 0.0) secs = std::max(1.0, secs);
        rest = end ? std::string(end) : std::string();
        while (!rest.empty() && rest[0] == ' ') rest.erase(0, 1);
    }
    const uint8_t s = static_cast<uint8_t>(slot);
    if (!PortSquad::Get().ClaimOf(s)) Log("PortBorrow: lend: Player " + std::to_string(s + 1) + " has no claim (lending anyway)");
    SetLend(s, true, rest.empty() ? "probe" : rest);
    m_lend[s].forcedUntilMs = secs > 0.0 ? EngineBridge::NowMs() + secs * 1000.0 : 0.0;
}

// `cooptest story`: what the story does with each squad member right now (works without a session).
void PortBorrow::ProbeStory() {
    EngineBridge& eb = EngineBridge::Get();
    int n = 0;
    for (APawn* p : PortGame::SquadMembers()) {
        std::string ignored;
        std::string use = StoryUseOf(p, false, nullptr, true, &ignored);
        Log("PortBorrow: story " + eb.NameWithNumber(p) + ": " + (use.empty() ? "free" : use) + (ignored.empty() ? "" : " (ignored: " + ignored + ")") +
            (HostInScene() ? " [cutscene/conversation here]" : ""));
        ++n;
    }
    if (!n) Log("PortBorrow: story: no squad members here");
}

void PortBorrow::ProbeInfo() const {
    std::string line = "PortBorrow: lends";
    for (uint8_t s = 1; s < kMaxPlayers; ++s)
        line += " P" + std::to_string(s + 1) + "=" + (m_lend[s].active ? "lent (" + m_lend[s].reason + ")" : std::string("no"));
    Log(line + "; ours " + (m_mineLent ? "lent (" + m_mineReason + ")" : std::string("not lent")) + "; setting " +
        (GameState::Get().Settings().storyBorrow.load() ? "on" : "off"));
}

} // namespace ME3Coop
