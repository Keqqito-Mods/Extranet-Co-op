// v0.16.0 (ME1/ME2 port, step 2): ME3's game layer. Each function runs the modules, in the order, that the shared
// code (DllMain, NetManager, EngineBridge, GameState, Hooks) called directly up to v0.15.1.
#include "GameLayer.hpp"

#include <algorithm>
#include <string>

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

void PreTick() {
    SquadManager::Get().RefreshPawnCache();   // before any handler looks up pawns this frame
    WalkBodies::Get().ForgetOldWorld();       // v0.21.64 (R2452-1): nor may one get a body of the last world
}

void Tick() {
    SquadManager::Get().Tick();
    WorldSync::Get().Tick();
    SaveSync::Get().Tick();
    ProbeConsole::Get().Tick();               // v0.16.0: the command file (was the first thing in BodyProbe::Tick)
    BodyProbe::Get().Tick();
    CoopHud::Get().Tick();
    LogBundle::Get().Tick();
    PuppetFx::Get().Tick();
    PowerCastFx::Get().Tick();                // v0.18.4 (D1)
    CoopRegen::Get().Tick();                  // v0.18.6 (D-b): slower health regen on players' squadmates
    SquadMenu::Get().Tick();                  // v0.18.5: holds the squadmate still while the menu is open
    ExtraPowers::Get().Tick();                // v0.18.10 (B4): saved extra powers back after a load; the host's rules
    ClientCamera::Get().Tick();
    MissionIntro::Get().Tick();
    WalkBodies::Get().Tick();
    LootSync::Get().Tick();
    SquadLoadout::Get().Tick();               // v0.13.0 (stage 9 §3)
    StoreSync::Get().Tick();                  // v0.14.0 (stage 9 F1)
    ComboSync::Get().Tick();
    SyncActions::Get().Tick();
    ExtraEnemies::Get().Tick();
    EnemyCensus::Get().Tick();                // v0.15.0 (3-player session fix 2)
    PowerPets::Get().Tick();                  // v0.18.27: drones, turrets and decoys on every screen
    CutsceneWatch::Get().Tick();              // v0.15.0 (problem 3: cutscene props/effects, logging)
    GalaxyView::Get().Tick();
    GalaxyHelm::Get().Tick();                 // v0.18.125
    PlotSync::Get().Tick();
    CombatSync::Get().Tick();
    HotbarSync::Get().Tick();                 // v0.17.0 (P6)
    CutsceneWatch::Get().SettleSceneShepard();   // v0.21.159 (E3910-2)
    KismetSync::Get().Tick();
    SquadManager::Get().ReleaseIfLevelLeaves();   // v0.21.180 (E4117-4): after everything that streams levels
    OpNet::Tick();                            // v0.18.94 (census #4)
    StateReport::Get().Tick();                // v0.21.23 (automation item 1): our tracked actors to the state net
    StateNet::Tick();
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
}

void NoteTickCost(double ms) {
    ClientCamera::Get().NoteTickCost(ms);
}

void OnSessionStarted() {
    SquadManager::Get().OnSessionStarted();
}

void OnSessionEnded() {
    ExtraPowers::Get().OnSessionEnded();      // v0.18.10 (B4)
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
