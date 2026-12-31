// v0.16.0 (ME1/ME2 port, step 2): ME3's game layer. Each function runs the modules, in the order, that the shared
// code (DllMain, NetManager, EngineBridge, GameState, Hooks) called directly up to v0.15.1.
#include "GameLayer.hpp"

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Network/PacketDefs.hpp"
#include "UI/LobbyUI.hpp"
#include "Util/KeyNames.hpp"
#include "Util/Validation.hpp"
#include "BodyProbe.hpp"
#include "ClientCamera.hpp"
#include "CombatSync.hpp"
#include "CoopRegen.hpp"
#include "HotbarSync.hpp"
#include "ComboSync.hpp"
#include "CoopHud.hpp"
#include "CutsceneWatch.hpp"
#include "EnemyCensus.hpp"
#include "EngineBridge.hpp"
#include "ExtraEnemies.hpp"
#include "GalaxyView.hpp"
#include "GalaxyHelm.hpp"
#include "GameState.hpp"
#include "KismetSync.hpp"
#include "OpNet.hpp"
#include "StateNet.hpp"
#include "StateReport.hpp"
#include "LogBundle.hpp"
#include "LootSync.hpp"
#include "MissionIntro.hpp"
#include "HostJoin.hpp"
#include "SoloMode.hpp"
#include "PlotSync.hpp"
#include "ProbeConsole.hpp"
#include "PowerCastFx.hpp"
#include "PowerPets.hpp"
#include "SquadMenu.hpp"
#include "PuppetFx.hpp"
#include "SaveSync.hpp"
#include "SquadLoadout.hpp"
#include "SquadManager.hpp"
#include "SquadUpgrade.hpp"
#include "ExtraPowers.hpp"
#include "StoreSync.hpp"
#include "SyncActions.hpp"
#include "WalkBodies.hpp"
#include "WorldSync.hpp"

namespace ME3Coop {
namespace GameLayer {

void Initialize() {
    SaveSync::Get().Initialize();
    SquadManager::Get().Initialize();
    WorldSync::Get().Initialize();
    CombatSync::Get().Initialize();
    KismetSync::Get().Initialize();
    OpNet::Initialize();                      // v0.18.94 (census #4): the op net's digests
    StateNet::Initialize();                   // v0.21.23 (automation item 1): the state net's digests
    CoopHud::Get().Initialize();
    LogBundle::Get().Initialize();
    PuppetFx::Get().Initialize();
    WalkBodies::Get().Initialize();        // v0.18.68 (X2): BodyAnim
    LootSync::Get().Initialize();
    ComboSync::Get().Initialize();
    PowerCastFx::Get().Initialize();       // v0.18.4 (D1)
    CoopRegen::Get().Initialize();         // v0.18.6 (D-b)
    SquadMenu::Get().Initialize();         // v0.18.5 (WORKLIST_2026-10-20c)
    ExtraPowers::Get().Initialize();       // v0.18.10 (WORKLIST_2026-10-23 B4)
    SyncActions::Get().Initialize();
    ExtraEnemies::Get().Initialize();
    EnemyCensus::Get().Initialize();       // v0.15.0 (3-player session fix 2)
    SquadUpgrade::Get().Initialize();
    SquadLoadout::Get().Initialize();      // v0.13.0 (stage 9 §3)
    StoreSync::Get().Initialize();         // v0.14.0 (stage 9 F1)
    MissionIntro::Get().Initialize();      // v0.14.0 (stage 9 F3)
    GalaxyView::Get().Initialize();
    GalaxyHelm::Get().Initialize();       // v0.18.125: one pilot at the galaxy map
    PlotSync::Get().Initialize();
}

// v0.21.187 (me3-qa 004227: our tick took 9.5 to 12.4 ms of every frame, and only the whole was measured): the time each module takes,
// one line a minute in a session, as ME2's PortLayer
struct Cost { const char* name; double sum, worst; };
std::vector<Cost> s_costs;
const char* s_tickMost = "";
double s_tickMostMs = 0;

void NoteModule(const char* name, double ms) {
    if (ms > s_tickMostMs) { s_tickMostMs = ms; s_tickMost = name; }
    for (Cost& c : s_costs) if (c.name == name) { c.sum += ms; c.worst = std::max(c.worst, ms); return; }
    s_costs.push_back({ name, ms, ms });
}

struct Lap {
    double at = EngineBridge::NowMs();
    void operator()(const char* name) { const double t = EngineBridge::NowMs(); NoteModule(name, t - at); at = t; }
};

// v0.21.190: for the slow tick line (me2-code's idea): did the game thread run all that time, or did something else have the processor?
static double s_preAt = 0;
static uint64_t s_cycles0 = 0, s_tsc0 = 0;
static double s_preEnd = 0, s_tickEnd = 0;   // v0.21.196 (004257: 10 to 15 ms on the host now and then, in no module)
static uint64_t ThreadCycles() {
    ULONG64 c = 0;
    return QueryThreadCycleTime(GetCurrentThread(), &c) ? c : 0;
}

void PreTick() {
    s_tickMostMs = 0;
    s_tickMost = "";
    s_preAt = EngineBridge::NowMs();
    s_cycles0 = ThreadCycles();
    s_tsc0 = __rdtsc();
    Lap lap;
    SquadManager::Get().RefreshPawnCache(); lap("SquadManager.RefreshPawnCache");   // before any handler looks up pawns this frame
    WalkBodies::Get().ForgetOldWorld(); lap("WalkBodies.ForgetOldWorld");       // v0.21.64 (R2452-1): nor may one get a body of the last world
    s_preEnd = EngineBridge::NowMs();
    s_tickEnd = 0;
}

void Tick() {
    if (s_preEnd > 0) NoteModule("(packets, Steam, queued tasks)", EngineBridge::NowMs() - s_preEnd);   // v0.21.196
    Lap lap;
    SquadManager::Get().Tick(); lap("SquadManager");
    WorldSync::Get().Tick(); lap("WorldSync");
    SaveSync::Get().Tick(); lap("SaveSync");
    ProbeConsole::Get().Tick(); lap("ProbeConsole");               // v0.16.0: the command file (was the first thing in BodyProbe::Tick)
    BodyProbe::Get().Tick(); lap("BodyProbe");
    SoloMode::Get().Tick(); lap("SoloMode");                    // v0.21.266
    CoopHud::Get().Tick(); lap("CoopHud");
    LogBundle::Get().Tick(); lap("LogBundle");
    PuppetFx::Get().Tick(); lap("PuppetFx");
    HostJoin::Get().Tick(); lap("HostJoin");                    // v0.21.275 (D34)
    PowerCastFx::Get().Tick(); lap("PowerCastFx");                // v0.18.4 (D1)
    CoopRegen::Get().Tick(); lap("CoopRegen");                  // v0.18.6 (D-b): slower health regen on players' squadmates
    SquadMenu::Get().Tick(); lap("SquadMenu");                  // v0.18.5: holds the squadmate still while the menu is open
    ExtraPowers::Get().Tick(); lap("ExtraPowers");                // v0.18.10 (B4): saved extra powers back after a load; the host's rules
    ClientCamera::Get().Tick(); lap("ClientCamera");
    MissionIntro::Get().Tick(); lap("MissionIntro");
    WalkBodies::Get().Tick(); lap("WalkBodies");
    LootSync::Get().Tick(); lap("LootSync");
    SquadLoadout::Get().Tick(); lap("SquadLoadout");               // v0.13.0 (stage 9 §3)
    StoreSync::Get().Tick(); lap("StoreSync");                  // v0.14.0 (stage 9 F1)
    ComboSync::Get().Tick(); lap("ComboSync");
    SyncActions::Get().Tick(); lap("SyncActions");
    ExtraEnemies::Get().Tick(); lap("ExtraEnemies");
    EnemyCensus::Get().Tick(); lap("EnemyCensus");                // v0.15.0 (3-player session fix 2)
    PowerPets::Get().Tick(); lap("PowerPets");                  // v0.18.27: drones, turrets and decoys on every screen
    CutsceneWatch::Get().Tick(); lap("CutsceneWatch");              // v0.15.0 (problem 3: cutscene props/effects, logging)
    GalaxyView::Get().Tick(); lap("GalaxyView");
    GalaxyHelm::Get().Tick(); lap("GalaxyHelm");                 // v0.18.125
    PlotSync::Get().Tick(); lap("PlotSync");
    CombatSync::Get().Tick(); lap("CombatSync");
    HotbarSync::Get().Tick(); lap("HotbarSync");                 // v0.17.0 (P6)
    CutsceneWatch::Get().SettleSceneShepard(); lap("CutsceneWatch.SettleSceneShepard");   // v0.21.159 (E3910-2)
    KismetSync::Get().Tick(); lap("KismetSync");
    SquadManager::Get().ReleaseIfLevelLeaves(); lap("SquadManager.ReleaseIfLevelLeaves");   // v0.21.180 (E4117-4): after everything that streams levels
    OpNet::Tick(); lap("OpNet");                            // v0.18.94 (census #4)
    StateReport::Get().Tick(); lap("StateReport");                // v0.21.23 (automation item 1): our tracked actors to the state net
    StateNet::Tick(); lap("StateNet");
    // v0.18.10 (WORKLIST_2026-10-23 B7.2): the first world that settles after the main menu closes the launch-open
    // overlay, unless this PC is joining a session (its status lines are worth reading) or the player used it already
    // v0.18.11 (WORKLIST_2026-10-23b F3): the main menu never settles (no pawn), so "came from the menu" is noted whenever
    // the map is EntryMenu, and the game starts there anyway
    static uint64_t s_settledEpoch = 0;
    static bool s_fromMenu = true;
    EngineBridge& eb = EngineBridge::Get();
    const std::string map = eb.MapName();
    if (KeyNamesDetail::SameNoCase(map, "EntryMenu")) s_fromMenu = true;
    else if (eb.WorldSettled() && eb.WorldEpoch() != s_settledEpoch) {
        s_settledEpoch = eb.WorldEpoch();
        if (s_fromMenu && !NetManager::Get().IsClient()) LobbyUI::Get().RequestAutoHide();
        s_fromMenu = false;
    }
    s_tickEnd = EngineBridge::NowMs();
}

void NoteTickCost(double ms) {
    ClientCamera::Get().NoteTickCost(ms);
    static double s_since = 0, s_sum = 0, s_worst = 0, s_worstInMs = 0;
    static const char* s_worstIn = "";
    static int s_ticks = 0, s_over10 = 0, s_over20 = 0, s_over50 = 0;
    const double now = EngineBridge::NowMs();
    if (s_tickEnd > 0 && s_preAt > now - ms) {   // v0.21.196: this tick ran to its end
        NoteModule("(world, map name, gamepad)", s_preAt - (now - ms));
        NoteModule("(state for the overlay)", now - s_tickEnd);
    }
    const bool on = NetManager::Get().IsActive() && EngineBridge::Get().InGame();
    static int s_slowLines = 0;
    if (on && ms >= 50.0 && s_preAt > 0 && s_slowLines < 10) {   // v0.21.190: as they happen, at most 10 a minute
        ++s_slowLines;
        const uint64_t cycles = ThreadCycles() - s_cycles0, tsc = __rdtsc() - s_tsc0;
        const double span = now - s_preAt, ran = tsc ? span * static_cast<double>(cycles) / static_cast<double>(tsc) : 0.0;
        const EngineBridge::TickTrace& trace = EngineBridge::Get().Trace();
        char slow[400];
        snprintf(slow, sizeof(slow), "GameLayer: this tick took %.1f ms (most: %s %.1f); the game thread ran for %.1f of the last %.1f ms; %d packets (longest: type %d, %.1f), %d queued tasks (longest %.1f)",
                 ms, s_tickMost, s_tickMostMs, ran, span, trace.packets, trace.packetType, trace.packetMs, trace.tasks, trace.taskMs);
        std::string text = slow;
        if (trace.callMs > 0) { snprintf(slow, sizeof(slow), "; longest call into the game %.1f: ", trace.callMs); text += slow + trace.call; }
        if (trace.partMs >= 5.0) { snprintf(slow, sizeof(slow), "; %s %.1f", trace.part, trace.partMs); text += slow; }   // me2-code's 3ef5f4091
        Log(text);
    }
    // the host's 10 to 15 ms in no module (004257) stay under the line above: the minute's longest such part
    static double s_partMs = 0;
    static const char* s_part = "";
    static int s_part5 = 0;
    {
        const EngineBridge::TickTrace& trace = EngineBridge::Get().Trace();
        if (trace.partMs > s_partMs) { s_partMs = trace.partMs; s_part = trace.part; }
        s_part5 += trace.partMs > 5.0;
    }
    if (on && s_ticks > 0 && now - s_since < 60000.0) {
        ++s_ticks;
        s_sum += ms;
        if (ms > s_worst) { s_worst = ms; s_worstIn = s_tickMost; s_worstInMs = s_tickMostMs; }
        s_over10 += ms > 10.0; s_over20 += ms > 20.0; s_over50 += ms > 50.0;
        return;
    }
    if (on && s_ticks > 0) {
        double inModules = 0;
        for (const Cost& c : s_costs) inModules += c.sum;
        char line[320];
        snprintf(line, sizeof(line), "GameLayer: our tick over %.0f s: %.2f ms on average of a %.1f ms frame; over 10 ms %d, 20 ms %d, 50 ms %d of %d; worst %.1f ms (%.1f in %s); most:",
                 (now - s_since) / 1000.0, s_sum / s_ticks, (now - s_since) / s_ticks, s_over10, s_over20, s_over50, s_ticks, s_worst, s_worstInMs, s_worstIn);
        std::string text = line;
        auto list = [&](size_t most) {
            for (size_t i = 0; i < s_costs.size() && i < most; ++i) {
                snprintf(line, sizeof(line), " %s %.2f (worst %.1f),", s_costs[i].name, s_costs[i].sum / s_ticks, s_costs[i].worst);
                text += line;
            }
        };
        std::sort(s_costs.begin(), s_costs.end(), [](const Cost& a, const Cost& b) { return a.sum > b.sum; });
        list(8);
        snprintf(line, sizeof(line), " outside the modules %.2f; longest single ones:", std::max(0.0, s_sum - inModules) / s_ticks);
        text += line;
        std::sort(s_costs.begin(), s_costs.end(), [](const Cost& a, const Cost& b) { return a.worst > b.worst; });
        list(5);
        text.pop_back();
        if (s_partMs >= 1.0) { snprintf(line, sizeof(line), "; timed parts: longest %.1f (%s), over 5 ms %d times", s_partMs, s_part, s_part5); text += line; }
        Log(text);
    }
    // a new minute (or none: no session, no world); this tick belongs to no minute
    for (Cost& c : s_costs) c.sum = c.worst = 0;
    s_since = now;
    s_sum = s_worst = s_worstInMs = 0;
    s_worstIn = "";
    s_partMs = 0; s_part = ""; s_part5 = 0;
    s_over10 = s_over20 = s_over50 = s_slowLines = 0;
    s_ticks = on ? 1 : 0;
}

void OnSessionStarted() {
    SquadManager::Get().OnSessionStarted();
}

void OnSessionEnded() {
    ExtraPowers::Get().OnSessionEnded();      // v0.18.10 (B4)
    HostJoin::Get().OnSessionEnded();         // v0.21.275
    SoloMode::Get().OnSessionEnded();         // v0.21.266: before SquadManager forgets the players
    CoopHud::Get().OnSessionEnded();
    CombatSync::Get().RestoreDamageScale();
    PuppetFx::Get().OnSessionEnded();
    PowerCastFx::Get().OnSessionEnded();      // v0.18.4 (D1): copies back to ROLE_Authority
    CoopRegen::Get().OnSessionEnded();        // v0.18.6 (D-b): the game's regen back
    SquadMenu::Get().OnSessionEnded();        // v0.18.5: closed, input back
    HotbarSync::Get().OnSessionEnded();       // v0.17.0
    ClientCamera::Get().OnSessionEnded();
    WalkBodies::Get().OnSessionEnded();
    LootSync::Get().OnSessionEnded();
    SquadLoadout::Get().OnSessionEnded();
    StoreSync::Get().OnSessionEnded();
    EnemyCensus::Get().OnSessionEnded();   // v0.15.0
    PowerPets::Get().OnSessionEnded();     // v0.18.27: our copies destroyed, our own pets fight again
    MissionIntro::Get().OnSessionEnded();
    KismetSync::Get().OnSessionEnded();       // v0.18.2 (P6): hub gates, demoted uses, the host's open prompt
    SyncActions::Get().OnSessionEnded();
    GalaxyView::Get().OnSessionEnded();
    GalaxyHelm::Get().OnSessionEnded();
    PlotSync::Get().OnSessionEnded();
    SquadManager::Get().OnSessionEnded();
    WorldSync::Get().OnSessionEnded();
}

void OnPlayerJoined(uint8_t slot, bool realJoin) {
    SquadManager::Get().OnPlayerJoined(slot);
    WorldSync::Get().OnPlayerJoined(slot);
    SaveSync::Get().OnPlayerJoined(slot);              // v0.18.6 (T2): where the host is
    if (realJoin) SaveSync::Get().HostRequestSave("Player " + std::to_string(slot + 1) + " joined");
    CombatSync::Get().OnPlayerJoined(slot);
}

void OnPlayerLeft(uint8_t slot) {
    SquadManager::Get().OnPlayerLeft(slot);
}

void FillHandshakeResponse(HandshakeResponsePacket& resp) {
    EngineBridge& eb = EngineBridge::Get();
    if (eb.InMission()) CopyToField(resp.currentMissionMap, eb.MapName());
    HostSaveInfo info = SaveSync::Get().GetHostSaveInfo();
    if (info.valid) {
        CopyToField(resp.saveCareerFolder, info.career);
        CopyToField(resp.saveFileName, info.file);
        resp.saveFileSizeBytes = info.sizeBytes;
        resp.saveFileAgeSeconds = info.ageSeconds;
    }
}

void OnHostSaveAdvertised(const HandshakeResponsePacket& resp) {
    SaveSync::Get().OnHostSaveAdvertised(SafeString(resp.saveCareerFolder), SafeString(resp.saveFileName),
                                         resp.saveFileSizeBytes, resp.saveFileAgeSeconds);
}

void OnJoinedHost(const HandshakeResponsePacket& resp) {
    // v0.4.4: the host saves for us when we join; that save downloads and loads by itself.
    if (GameState::Get().Settings().autoLoadHostSave.load()) SaveSync::Get().AwaitHostSave("joining");

    SquadManager::Get().OnSessionStarted();
    std::string hostMap = SafeString(resp.currentMissionMap);
    if (!hostMap.empty()) WorldSync::Get().OnHostMapAnnounced(hostMap);
}

void RequestPower(int index) {
    CombatSync::Get().RequestPower(index);
}

void SendChat(const std::string& text) {
    CoopHud::Get().SendChat(text);
}

void RunProbeCommand(const std::string& line) {
    BodyProbe::Get().RunCommand(line);
}

void FillSnapshot(GameSnapshot& s) {
    NetManager& net = NetManager::Get();
    SquadManager& squad = SquadManager::Get();
    CombatSync& combat = CombatSync::Get();
    WorldSync& world = WorldSync::Get();

    s.inCinematic = world.LocalCinematic() || world.HostInCinematic();
    {   // C6 (WORKLIST_2026-10-22b): GameMode_GUI 9, Movie 10, Galaxy 11, Orbital 12
        const int mode = EngineBridge::Get().CurrentGameMode();
        s.fullScreenGui = mode >= Sdk::kGameModeGUI && mode <= 12;
        // v0.21.66 (me3-qa 002524 n17: 'Just A Teqqito - Shepard' floated mid-screen over a black screen and a full fade): the
        // game's black screen up (WorldSync::BlackScreenUp) or the camera faded out (FadeAmount > 0.9, as StateReport counts it)
        // hides nothing of the world but the mod's own drawing, so it counts as a full-screen screen for the overlay too
        if (!s.fullScreenGui && EngineBridge::Get().InGame()) {
            UObject* pc = EngineBridge::Get().PC();
            UObject* cam = pc && EngineBridge::Get().IsLiveObject(pc) ? Field<UObject*>(pc, Sdk::PC_PlayerCamera) : nullptr;
            const float fade = cam && EngineBridge::Get().IsLiveObject(cam) ? Field<float>(cam, Sdk::Camera_FadeAmount) : 0.0f;
            s.fullScreenGui = world.BlackScreenShown() || fade > 0.9f;
        }
    }

    for (uint8_t i = 0; i < kMaxPlayers; ++i) s.claims[i] = squad.ClaimOf(i);
    for (int id = 1; id <= kSquadmateCount; ++id) {
        const SquadmateInfo* info = GetSquadmateInfo(static_cast<SquadmateID>(id));
        if (!info) continue;
        RosterEntry e;
        e.id = info->id;
        e.name = info->name;
        e.role = info->role;
        const auto& avail = squad.Available();
        e.available = std::find(avail.begin(), avail.end(), info->id) != avail.end();
        for (uint8_t slot = 0; slot < kMaxPlayers; ++slot) if (s.claims[slot] == info->id) e.claimedBySlot = slot;
        s.roster.push_back(e);
    }
    s.possessing = squad.IsPossessing();
    s.possessionStatus = squad.PossessionStatus();

    auto stats = combat.GetStats();
    s.enemiesTracked = stats.tracked;
    s.enemiesUnmatched = stats.unmatched;
    s.enemiesOrphaned = stats.orphaned;
    s.damageReportsSent = stats.reportsSent;
    s.damageReportsApplied = stats.reportsApplied;
    s.myPowers = combat.MyPowers();
    s.lastPowerResult = combat.LastPowerResult();
    s.myVitals = squad.MyVitals();
    s.myDowned = squad.MyVitals().downed != 0;
    s.selfUpSeconds = squad.SelfUpSeconds();   // v0.21.275 (D35)
    HostJoin::Get().FillSnapshot(s);           // D34
    s.hostDowned = squad.HostDowned();
    // v0.21.106 (me3-qa 003298, Kill_Laser's KillPawn on Tuchanka's road): the game's own failure screen came up while the co-op
    // revive ran, and our 'SHEPARD DOWN' banner sat on top of it. Once the mission has failed no revive can help: no banner.
    if (s.hostDowned && CutsceneWatch::Get().MissionFailedShown()) s.hostDowned = false;
    s.medigelReady = squad.MedigelReady();
    s.reviverDistance = squad.ReviverDistance();
    s.bleedOutSeconds = squad.BleedOutSeconds();
    s.squadMedigel = squad.SquadMedigel();

    const HostSaveStatus& hs = SaveSync::Get().ClientStatus();
    s.hostSaveKnown = hs.known;
    s.hostSaveCareer = hs.career;
    s.hostSaveFile = hs.file;
    s.hostSaveAgeSeconds = hs.ageSeconds;
    s.hostSaveHaveCopy = hs.haveCopy;
    s.hostSaveLoadedHere = hs.loadedHere;

    const DialogueStatePacket& d = world.RemoteDialogue();
    s.dialogueActive = net.IsClient() && d.active;
    if (s.dialogueActive) {
        s.dialogueSubtitle = SafeString(d.subtitle);
        for (uint8_t i = 0; i < d.numReplies && i < kMaxDialogueReplies; ++i) s.dialogueReplies.push_back(SafeString(d.replies[i]));
        s.dialogueSelected = -1;   // protocol 424: that byte now carries the host's voting setting
    }

    s.probeStatus = BodyProbe::Get().Status();
    squad.FillHud(s);
    CoopHud::Get().FillSnapshot(s);
}

} // namespace GameLayer
} // namespace ME3Coop
