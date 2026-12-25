// v0.19.0: the game layer of both ports (ME1 and ME2): the co-op modules in src/Game/Port, in ME3's order. Replaces the
// v0.16.0 skeletons' src/Game/LE1|LE2/GameLayer.cpp; the game-specific half is src/Game/<game>/PortGame<game>.cpp and
// EngineBridgeGame.cpp.
#include "GameLayer.hpp"

#include <string>

#include "Core/GameInfo.hpp"
#include "Core/Log.hpp"
#include "OpNet.hpp"
#include "StateNet.hpp"
#include "PortStateNet.hpp"
#include "PortOpResult.hpp"
#include "Network/NetManager.hpp"
#include "Network/PacketDefs.hpp"
#include "Network/PacketInject.hpp"
#include "Util/Validation.hpp"
#include "EngineBridge.hpp"
#include "GameState.hpp"
#include "PortCombat.hpp"
#include "PortFx.hpp"
#include "PortGame.hpp"
#include "PortHud.hpp"
#include "PortKismet.hpp"
#include "PortBorrow.hpp"
#include "PortPlot.hpp"
#include "PortProbe.hpp"
#include "PortRanks.hpp"
#include "PortRegen.hpp"
#include "PortHelm.hpp"
#include "PortLoot.hpp"
#include "PortIntro.hpp"
#include "PortCastFx.hpp"
#include "PortReact.hpp"
#include "PortScenes.hpp"
#include "PortCensus.hpp"
#include "PortRevive.hpp"
#include "PortSave.hpp"
#include "PortSquad.hpp"
#include "PortTalk.hpp"
#include "PortWorld.hpp"
#include "ProbeConsole.hpp"

namespace ME3Coop {
namespace GameLayer {

void Initialize() {
    // ME2 v0.21.35 (me2-qa 001925: `inject claim from=2 squad=tali` claimed Thane in ME2; me3-code cc5f338d): `squad=` names through
    // this game's own table (PortGameLE1/LE2 IdFromName)
    SetSquadNameResolver([](const std::string& n, uint8_t& id) { id = PortGame::IdFromName(n); return id != 0; });
    PortSave::Get().Initialize();
    PortSquad::Get().Initialize();
    PortWorld::Get().Initialize();
    PortCombat::Get().Initialize();
    PortTalk::Get().Initialize();
    PortKismet::Get().Initialize();
    PortPlot::Get().Initialize();
    PortHud::Get().Initialize();
    PortFx::Get().Initialize();
    PortBorrow::Get().Initialize();
    PortRanks::Get().Initialize();
    PortScenes::Get().Initialize();
    PortCensus::Get().Initialize();
    PortRevive::Get().Initialize();
    PortRegen::Get().Initialize();      // v0.19.10 (Track 3 item 7)
    PortHelm::Get().Initialize();       // v0.19.152: the galaxy map's helm (one pilot at a time)
    PortLoot::Get().Initialize();       // v0.19.12 (Track 3 item 1)
    PortIntro::Get().Initialize();      // v0.19.13 (Track 3 item 4)
    PortReact::Get().Initialize();      // v0.20.23 (ME1, 000599): hit reactions on copies
    PortCastFx::Get().Initialize();     // v0.19.16 (Track 3 item 5)
    OpNet::Initialize();                // v0.19.119 (census #4): the op net's digests
    StateNet::Initialize();             // ME1 v0.21.147 (automation item 1): the cross-screen state diff's digests
    PortOpResult::Get().Initialize();   // v0.19.121 (census C): random picks follow the host
    Log(std::string("GameLayer (") + GameInfo::kGameTitle + "): co-op modules ready (squad, story borrowing, ranks, scenes, enemy census, host revive, co-op regen, loot, squad selection hold, saves, world, combat, shots, conversations, voting, Kismet, plot, chat)");
}

void PreTick() {
    PortSquad::Get().RefreshPawnCache();   // before any handler looks up pawns this frame
}

void Tick() {
    PortSquad::Get().Tick();
    PortBorrow::Get().Tick();              // after the squad: lends decided on this frame's claims
    PortRevive::Get().Tick();
    PortRegen::Get().Tick();               // v0.19.10: after the squad (its claims and possession are this frame's)
    PortWorld::Get().Tick();
    PortHelm::Get().Tick();                // v0.19.152
    PortSave::Get().Tick();
    ProbeConsole::Get().Tick();
    PortProbe::Get().Tick();               // cooptest feed (single-PC tests)
    PortGame::ProbeTick();                 // the Stage 1 watchers (pause, conversation, loadsave checks)
    PortHud::Get().Tick();
    PortTalk::Get().Tick();
    PortRanks::Get().Tick();
    PortPlot::Get().Tick();
    PortCombat::Get().Tick();
    PortCensus::Get().Tick();             // after the combat mirror: its unmatched list is fresh
    PortLoot::Get().Tick();               // v0.19.12: pickups through the host
    PortIntro::Get().Tick();              // v0.19.13: the squad selection hold and the clients' cover
    PortReact::Get().Tick();              // v0.20.23
    PortCastFx::Get().Tick();             // v0.19.16: other players' casts (fake casts on copies)
    PortFx::Get().Tick();                  // after the combat mirror: the puppets it replays on are indexed
    PortKismet::Get().Tick();
    PortScenes::Get().Tick();             // after the Kismet mirror: a mirrored event may have run an op already
#if ME_GAME == 1
    PortSquad::Get().ReleaseIfLevelLeaves();   // v0.21.360
#endif
    OpNet::Tick();                        // v0.19.119 (census #4)
    PortStateNet::Tick();                 // ME1 v0.21.147 (automation item 1): our reports, round robin
    StateNet::Tick();                     // then the digests and comparisons
    PortOpResult::Get().Tick();           // v0.19.121: RandomSwitch links back on after a run that took the host's pick
}

void NoteTickCost(double) {}

void OnSessionStarted() {
    PortSquad::Get().OnSessionStarted();
}

void OnSessionEnded() {
    PortHud::Get().OnSessionEnded();
    PortOpResult::Get().OnSessionEnded();   // v0.19.121
    PortCombat::Get().OnSessionEnded();
    PortFx::Get().OnSessionEnded();
    PortTalk::Get().OnSessionEnded();
    PortKismet::Get().OnSessionEnded();
    PortPlot::Get().OnSessionEnded();
    PortBorrow::Get().OnSessionEnded();
    PortRanks::Get().OnSessionEnded();
    PortScenes::Get().OnSessionEnded();
    PortCensus::Get().OnSessionEnded();
    PortRevive::Get().OnSessionEnded();
    PortRegen::Get().OnSessionEnded();     // before the squad lets its pawns go
    PortHelm::Get().OnSessionEnded();      // v0.19.152: our galaxy uses back
    PortLoot::Get().OnSessionEnded();
    PortIntro::Get().OnSessionEnded();
    PortReact::Get().OnSessionEnded();
    PortCastFx::Get().OnSessionEnded();
    PortSquad::Get().OnSessionEnded();
    PortWorld::Get().OnSessionEnded();
}

void OnPlayerJoined(uint8_t slot, bool realJoin) {
    PortSquad::Get().OnPlayerJoined(slot);
    PortWorld::Get().OnPlayerJoined(slot);
    PortSave::Get().OnPlayerJoined(slot);              // v0.19.9 (D2): where the host is (HostMenuState)
    if (realJoin) PortSave::Get().HostRequestSave("Player " + std::to_string(slot + 1) + " joined");
}

void OnPlayerLeft(uint8_t slot) {
    PortSquad::Get().OnPlayerLeft(slot);
    PortHelm::Get().OnPlayerLeft(slot);                // v0.19.152: a pilot who leaves frees the helm
    PortSave::Get().OnPlayerLeft(slot);                // v0.19.10: a save asked for it is dropped
}

// The ports send the host's map whatever it is (ME3 sent mission maps only): a client on another map follows it.
void FillHandshakeResponse(HandshakeResponsePacket& resp) {
    EngineBridge& eb = EngineBridge::Get();
    if (eb.InGame() && eb.MapName() != "None") CopyToField(resp.currentMissionMap, eb.MapName());
    HostSaveInfo info = PortSave::Get().GetHostSaveInfo();
    if (info.valid) {
        CopyToField(resp.saveCareerFolder, info.career);
        CopyToField(resp.saveFileName, info.file);
        resp.saveFileSizeBytes = info.sizeBytes;
        resp.saveFileAgeSeconds = info.ageSeconds;
    }
}

void OnHostSaveAdvertised(const HandshakeResponsePacket& resp) {
    PortSave::Get().OnHostSaveAdvertised(SafeString(resp.saveCareerFolder), SafeString(resp.saveFileName),
                                         resp.saveFileSizeBytes, resp.saveFileAgeSeconds);
}

void OnJoinedHost(const HandshakeResponsePacket& resp) {
    if (GameState::Get().Settings().autoLoadHostSave.load()) PortSave::Get().AwaitHostSave("joining");
    PortSquad::Get().OnSessionStarted();
    const std::string hostMap = SafeString(resp.currentMissionMap);
    if (!hostMap.empty()) PortWorld::Get().OnHostMapAnnounced(hostMap);
}

void RequestPower(int index) { PortCombat::Get().RequestPower(index); }
void SendChat(const std::string& text) { PortHud::Get().SendChat(text); }
void RunProbeCommand(const std::string& line) { PortProbe::Get().Run(line); }

// v0.21.32: PortGame::ShowNotice's box
namespace { std::string s_noticeTitle, s_noticeText; double s_noticeUntilMs = 0; std::string s_coverTitle, s_coverText; }
} // namespace GameLayer
namespace PortGame {
namespace { bool s_aimPitchHave = false; int32_t s_aimPitch = 0; }   // v0.21.133 (ME1 K2)
void SetPuppetAimPitch(bool have, int32_t pitch) { s_aimPitchHave = have; s_aimPitch = pitch; }
bool PuppetAimPitch(int32_t& out) { if (!s_aimPitchHave) return false; out = s_aimPitch; return true; }
void SetScreenCover(const std::string& title, const std::string& text) {   // v0.21.124 (ME1 H5)
    if (title != GameLayer::s_coverTitle || text != GameLayer::s_coverText)
        Log(title.empty() ? std::string("Cover: lifted") : "Cover: " + title + ": " + text);
    GameLayer::s_coverTitle = title;
    GameLayer::s_coverText = title.empty() ? std::string() : text;
}
void ShowNotice(const std::string& title, const std::string& text, double ms) {
    GameLayer::s_noticeTitle = title;
    GameLayer::s_noticeText = text;
    GameLayer::s_noticeUntilMs = text.empty() ? 0 : EngineBridge::NowMs() + ms;
    if (!text.empty()) Log("Notice: " + title + ": " + text);
}
}
namespace GameLayer {

void FillSnapshot(GameSnapshot& s) {
    PortSquad& squad = PortSquad::Get();
    PortCombat& combat = PortCombat::Get();
    s.inCinematic = PortWorld::Get().LocalCinematic() || PortWorld::Get().HostInCinematic();
    {   // C6 (WORKLIST_2026-10-22b): full-screen game screens hide the name tags
        const std::string mode = PortGame::ModeName(EngineBridge::Get().CurrentGameMode());
        s.fullScreenGui = mode == "GUI" || mode == "Movie" || mode == "Galaxy" || mode == "Orbital" || mode == "Minigame";
    }
    squad.FillSnapshot(s);
    {   // ME2 v0.21.128 (me2-qa 003069): the power and weapon wheels write their power's name and text at the bottom left, under
        // our squadmate bar: no bar while one is open
        const std::string mode = PortGame::ModeName(EngineBridge::Get().CurrentGameMode());
        if (mode == "PowerWheel" || mode == "WeaponWheel") s.selfBar = false;
    }
    const auto st = combat.GetStats();
    s.enemiesTracked = st.tracked;
    s.enemiesUnmatched = st.unmatched;
    s.enemiesOrphaned = st.orphaned;
    s.damageReportsSent = st.reportsSent;
    s.damageReportsApplied = st.reportsApplied;
    s.myPowers = combat.MyPowers();
    s.lastPowerResult = combat.LastPowerResult();
    const HostSaveStatus& hs = PortSave::Get().ClientStatus();
    // v0.21.308 (me1-qa 003625): while the host can't save where it is, its newest file is from elsewhere (another career even): not shown
    // (the overlay's "Host is on ..." and Diagnostics' "Host save: ...")
    s.hostSaveKnown = hs.known && PortSave::Get().HostWhere() != HostMenuWhere::CantSaveHere;
    s.hostSaveCareer = hs.career;
    s.hostSaveFile = hs.file;
    s.hostSaveAgeSeconds = hs.ageSeconds;
    s.hostSaveHaveCopy = hs.haveCopy;
    s.hostSaveLoadedHere = hs.loadedHere;
    s.probeStatus = std::string("Host map: ") + (PortWorld::Get().HostMap().empty() ? "-" : PortWorld::Get().HostMap()) +
                    ", Kismet events sent " + std::to_string(PortKismet::Get().Sent()) + ", applied " + std::to_string(PortKismet::Get().Applied());
    PortHud::Get().FillSnapshot(s);
    PortTalk::Get().FillSnapshot(s);
    PortBorrow::Get().FillSnapshot(s);
    PortRanks::Get().FillSnapshot(s);
    PortRevive::Get().FillSnapshot(s);
    PortKismet::Get().FillSnapshot(s);     // v0.19.12 (Track 3 item 3): the hub-use prompt / request line
    PortIntro::Get().FillSnapshot(s);      // v0.19.13 (Track 3 item 4): the squad selection hold / cover
    if (!PortWorld::Get().HostOnGalaxyMap()) s.hostGalaxy.clear();   // v0.19.147 (the user 11 Nov ~16:25): where the host is on it
    else {
        const std::string where = PortWorld::Get().HostGalaxyLine();
        s.hostGalaxy = (where.empty() ? std::string("Choosing the next destination") : where) + "; you follow when the host lands";
    }
    PortHelm::Get().FillSnapshot(s);       // v0.19.152: a client at the helm: its box (after the host's line above)
    if (!s_noticeText.empty() && EngineBridge::NowMs() < s_noticeUntilMs) { s.noticeTitle = s_noticeTitle; s.noticeText = s_noticeText; s.noticeFrac = -1.0f; }
    else { s.noticeText.clear(); s_noticeText.clear(); }
    s.screenCoverTitle = s_coverTitle; s.screenCoverText = s_coverText;   // v0.21.124 (ME1 H5)
    if (!s.hubPrompt.empty()) s.hostGalaxy.clear();   // v0.20.129 (ME1 QA 001207): the host's prompt (e.g. a pilot's landing) isn't drawn over the galaxy box
}

} // namespace GameLayer
} // namespace ME3Coop
