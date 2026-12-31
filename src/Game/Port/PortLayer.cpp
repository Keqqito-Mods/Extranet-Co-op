// v0.19.0: the game layer of both ports (ME1 and ME2): the co-op modules in src/Game/Port, in ME3's order. Replaces the
// v0.16.0 skeletons' src/Game/LE1|LE2/GameLayer.cpp; the game-specific half is src/Game/<game>/PortGame<game>.cpp and
// EngineBridgeGame.cpp.
#include "GameLayer.hpp"

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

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
#include "PortRejoin.hpp"
#include "PortSelfUp.hpp"
#include "PortSolo.hpp"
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

#include <intrin.h>   // __rdtsc
#include <psapi.h>    // K32GetProcessMemoryInfo

namespace ME3Coop {
#if ME_GAME == 2
namespace PortGame { void KeepPossessedLevelTickEnd(); }   // PortGameLE2.cpp
#endif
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

// v0.21.252 (me2-qa 004212: 18 and 35 ms between a probe command and the end of the same tick): what our tick costs the game's frame.
// In a session, one line a minute: the average and worst tick, how many were slow, and the modules that took most. The work our
// ProcessEvent hook does outside the tick isn't in it. Game thread only.
namespace {
struct Cost { const char* name; double sum = 0, worst = 0; };
std::vector<Cost> s_costs;                          // one per module, by its name's address
const char* s_tickMost = "";                        // this tick's slowest module
double s_tickMostMs = 0;
// v0.21.256 (me2-qa 004230, F4230-1: one tick of 703 ms, 9.5 of it in a module): when each part of this tick began, and how long the
// game thread really ran in it (a thread's cycle count is in TSC ticks): far less than the tick means it waited or other work had the CPU
double s_preAt = 0, s_preEnd = 0, s_modulesAt = 0, s_modulesEnd = 0;
uint64_t s_cycles0 = 0, s_tsc0 = 0;
// v0.21.257 (me2-qa 004240: four slow ticks in one second on both copies, in different modules, the threads running): the page faults of
// the whole process and the thread's time inside Windows (counted in steps of about 16 ms) tell our work from memory being paged back in
DWORD s_faults0 = 0;
double s_kernel0 = 0;
DWORD PageFaults() { PROCESS_MEMORY_COUNTERS c{}; c.cb = sizeof(c); return K32GetProcessMemoryInfo(GetCurrentProcess(), &c, sizeof(c)) ? c.PageFaultCount : 0; }
double KernelMs() {
    FILETIME a, b, k, u;
    if (!GetThreadTimes(GetCurrentThread(), &a, &b, &k, &u)) return 0;
    return static_cast<double>((static_cast<uint64_t>(k.dwHighDateTime) << 32) | k.dwLowDateTime) / 10000.0;
}
uint64_t ThreadCycles() { ULONG64 c = 0; return QueryThreadCycleTime(GetCurrentThread(), &c) ? c : 0; }
struct Lap {
    double at = EngineBridge::NowMs();
    void operator()(const char* name) {
        const double now = EngineBridge::NowMs(), ms = now - at;
        at = now;
        auto it = std::find_if(s_costs.begin(), s_costs.end(), [&](const Cost& c) { return c.name == name; });
        if (it == s_costs.end()) { s_costs.push_back(Cost{ name }); it = s_costs.end() - 1; }
        it->sum += ms;
        it->worst = std::max(it->worst, ms);
        if (ms > s_tickMostMs) { s_tickMostMs = ms; s_tickMost = name; }
    }
};
} // namespace

void PreTick() {
    s_tickMostMs = 0;
    s_tickMost = "";
    s_modulesAt = s_modulesEnd = 0;
    s_faults0 = PageFaults();
    s_kernel0 = KernelMs();
    s_cycles0 = ThreadCycles();
    s_tsc0 = __rdtsc();
    Lap lap;
    s_preAt = lap.at;
    PortSquad::Get().RefreshPawnCache();   // before any handler looks up pawns this frame
    lap("pawn list");
    s_preEnd = lap.at;
}

void Tick() {
    Lap lap;
    s_modulesAt = lap.at;
    PortSquad::Get().Tick(); lap("PortSquad");
    PortBorrow::Get().Tick(); lap("PortBorrow");              // after the squad: lends decided on this frame's claims
    PortSelfUp::Get().Tick(); lap("PortSelfUp");             // before the revive: a player who goes down while the host is down is known there (E323-1)
    PortRevive::Get().Tick(); lap("PortRevive");
    PortSolo::Get().Tick(); lap("PortSolo");                 // after the squad, the lends and the revive
    PortRegen::Get().Tick(); lap("PortRegen");               // v0.19.10: after the squad (its claims and possession are this frame's)
    PortWorld::Get().Tick(); lap("PortWorld");
    PortHelm::Get().Tick(); lap("PortHelm");                // v0.19.152
    PortSave::Get().Tick(); lap("PortSave");
    ProbeConsole::Get().Tick(); lap("ProbeConsole");
    PortProbe::Get().Tick(); lap("PortProbe");               // cooptest feed (single-PC tests)
    PortGame::ProbeTick(); lap("ProbeTick");                 // the Stage 1 watchers (pause, conversation, loadsave checks)
    PortHud::Get().Tick(); lap("PortHud");
    PortTalk::Get().Tick(); lap("PortTalk");
    PortRanks::Get().Tick(); lap("PortRanks");
    PortPlot::Get().Tick(); lap("PortPlot");
    PortCombat::Get().Tick(); lap("PortCombat");
    PortCensus::Get().Tick(); lap("PortCensus");             // after the combat mirror: its unmatched list is fresh
    PortLoot::Get().Tick(); lap("PortLoot");               // v0.19.12: pickups through the host
    PortIntro::Get().Tick(); lap("PortIntro");              // v0.19.13: the squad selection hold and the clients' cover
    PortReact::Get().Tick(); lap("PortReact");              // v0.20.23
    PortCastFx::Get().Tick(); lap("PortCastFx");             // v0.19.16: other players' casts (fake casts on copies)
    PortFx::Get().Tick(); lap("PortFx");                  // after the combat mirror: the puppets it replays on are indexed
    PortRejoin::Get().Tick(); lap("PortRejoin");          // D34
    PortKismet::Get().Tick(); lap("PortKismet");
    PortScenes::Get().Tick(); lap("PortScenes");             // after the Kismet mirror: a mirrored event may have run an op already
#if ME_GAME == 1
    PortSquad::Get().ReleaseIfLevelLeaves(); lap("level keep");   // v0.21.360
#elif ME_GAME == 2
    PortGame::KeepPossessedLevelTickEnd(); lap("level keep");     // v0.21.251: ME2 asks the level back instead
#endif
    OpNet::Tick(); lap("OpNet");                        // v0.19.119 (census #4)
    PortStateNet::Tick(); lap("PortStateNet");                 // ME1 v0.21.147 (automation item 1): our reports, round robin
    StateNet::Tick(); lap("StateNet");                     // then the digests and comparisons
    PortOpResult::Get().Tick(); lap("PortOpResult");           // v0.19.121: RandomSwitch links back on after a run that took the host's pick
    s_modulesEnd = lap.at;
}

void NoteTickCost(double ms) {
    static double s_since = 0, s_sum = 0, s_worst = 0;
    static const char* s_worstIn = "";
    static double s_worstInMs = 0;
    static int s_ticks = 0, s_over5 = 0, s_over10 = 0, s_over20 = 0;
    static int s_slowLines = 0;
    static SYSTEMTIME s_worstAt{};
    const double now = EngineBridge::NowMs();
    const bool on = NetManager::Get().IsActive() && EngineBridge::Get().InGame();
    if (on && ms >= 100.0 && s_modulesEnd > 0 && s_slowLines < 10) {   // v0.21.256: at most 10 a minute, as they happen
        ++s_slowLines;
        const uint64_t cycles = ThreadCycles() - s_cycles0, tsc = __rdtsc() - s_tsc0;
        const double span = now - s_preAt, ran = tsc ? span * static_cast<double>(cycles) / static_cast<double>(tsc) : 0.0;
        char slow[420];
        snprintf(slow, sizeof(slow), "PortLayer: this tick took %.1f ms: before the pawn list %.1f, packets and queued work %.1f, modules %.1f (most: %s %.1f), after them %.1f; the game thread ran for %.1f of the last %.1f ms (%.0f inside Windows); %u page faults in the game",
                 ms, std::max(0.0, ms - span), s_modulesAt - s_preEnd, s_modulesEnd - s_modulesAt, s_tickMost, s_tickMostMs, now - s_modulesEnd, ran, span,
                 KernelMs() - s_kernel0, static_cast<unsigned>(PageFaults() - s_faults0));
        const EngineBridge::TickTrace& trace = EngineBridge::Get().Trace();
        std::string text = slow;
        snprintf(slow, sizeof(slow), "; %d packets (longest: type %d, %.1f), %d queued tasks (longest %.1f)", trace.packets, trace.packetType, trace.packetMs, trace.tasks, trace.taskMs);
        text += slow;
        if (trace.partMs >= 5.0) { snprintf(slow, sizeof(slow), "; %s %.1f", trace.part, trace.partMs); text += slow; }
        if (trace.callMs > 0) { snprintf(slow, sizeof(slow), "; longest call into the game %.1f: ", trace.callMs); text += slow + trace.call; }
        Log(text);
    }
    if (on && s_ticks > 0 && now - s_since < 60000.0) {
        ++s_ticks;
        s_sum += ms;
        if (ms > s_worst) { s_worst = ms; s_worstIn = s_tickMost; s_worstInMs = s_tickMostMs; GetLocalTime(&s_worstAt); }
        s_over5 += ms > 5.0; s_over10 += ms > 10.0; s_over20 += ms > 20.0;
        return;
    }
    if (on && s_ticks > 0) {
        double inModules = 0;
        for (const Cost& c : s_costs) inModules += c.sum;
        std::sort(s_costs.begin(), s_costs.end(), [](const Cost& a, const Cost& b) { return a.sum > b.sum; });
        char line[320];
        snprintf(line, sizeof(line), "PortLayer: our tick over %.0f s: %.2f ms on average of a %.1f ms frame; over 5 ms %d, 10 ms %d, 20 ms %d of %d; worst %.1f ms (%.1f in %s) at %02d:%02d:%02d.%03d; most:",
                 (now - s_since) / 1000.0, s_sum / s_ticks, (now - s_since) / s_ticks, s_over5, s_over10, s_over20, s_ticks, s_worst, s_worstInMs, s_worstIn,
                 s_worstAt.wHour, s_worstAt.wMinute, s_worstAt.wSecond, s_worstAt.wMilliseconds);
        std::string text = line;
        for (size_t i = 0; i < s_costs.size() && i < 6; ++i) {
            snprintf(line, sizeof(line), " %s %.2f (worst %.1f),", s_costs[i].name, s_costs[i].sum / s_ticks, s_costs[i].worst);
            text += line;
        }
        snprintf(line, sizeof(line), " outside the modules %.2f", std::max(0.0, s_sum - inModules) / s_ticks);
        text += line;
        std::string spikes;   // v0.21.256: the other modules that once took 20 ms or more
        for (size_t i = 6; i < s_costs.size(); ++i) {
            if (s_costs[i].worst < 20.0) continue;
            snprintf(line, sizeof(line), "%s%s %.1f", spikes.empty() ? "" : ", ", s_costs[i].name, s_costs[i].worst);
            spikes += line;
        }
        Log(text + (spikes.empty() ? "" : "; other worst values: " + spikes));
    }
    // a new minute (or none: no session, no world); this tick belongs to no minute
    for (Cost& c : s_costs) c.sum = c.worst = 0;
    s_since = now;
    s_sum = s_worst = s_worstInMs = 0;
    s_worstIn = "";
    s_over5 = s_over10 = s_over20 = s_slowLines = 0;
    s_worstAt = SYSTEMTIME{};
    s_ticks = on ? 1 : 0;
}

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
    PortRejoin::Get().OnSessionEnded();
    PortSolo::Get().OnSessionEnded();
    PortSelfUp::Get().OnSessionEnded();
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
#if ME_GAME == 1
    if (!info.fromEngine && !info.lastKnown) info.valid = false;   // v0.21.422 (RUNT2 000399): the newest file on disk isn't where we are
#endif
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
    PortRejoin::Get().FillSnapshot(s);
    PortSelfUp::Get().FillSnapshot(s);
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
#if ME_GAME == 1 || ME_GAME == 2   // ME2 from v0.21.306
    // v0.21.406 (me1-qa RUNT 004579; ME3's v0.21.146): in the session and waiting for the host's save at the main menu: one box for the whole wait
    static std::string s_waitLogged;
    std::string wait;
    if (NetManager::Get().IsClient() && NetManager::Get().IsHandshaken() && s.noticeText.empty() && PortSave::Get().AwaitingHostSave()) {   // v0.21.407 (E4582-1): not InGame(): ME1's menu has a player pawn; the map says it
        std::string map = EngineBridge::Get().MapName();
        for (char& c : map) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
        const uint8_t where = PortSave::Get().HostWhere();
        if (map == "entrymenu")
            wait = where == HostMenuWhere::MainMenu ? "You're in the session. The host is at the main menu; you join once the host is in a game."
                 : where == HostMenuWhere::CharacterCreation ? "You're in the session. The host is creating a character; you join once the game starts."
                 : PortSquad::Get().HostPlaysJoker() ? "You're in the session. The host is playing Joker in the Collectors' attack; you join when that is over."   // ME2 v0.21.316
                 : where == HostMenuWhere::CantSaveHere ? "You're in the session. The host's game can't save right now (a film, a conversation or a fight); you join as soon as it can."
                 : "You're in the session. Waiting for the host's save...";
    }
    if (!wait.empty()) { s.noticeTitle = "Extranet Co-op"; s.noticeText = wait; s.noticeFrac = -2.0f; }
    if (wait != s_waitLogged) { s_waitLogged = wait; Log("PortLayer: the main menu's wait box: " + (wait.empty() ? std::string("gone") : wait)); }
#endif
    s.screenCoverTitle = s_coverTitle; s.screenCoverText = s_coverText;   // v0.21.124 (ME1 H5)
    if (!s.hubPrompt.empty()) s.hostGalaxy.clear();   // v0.20.129 (ME1 QA 001207): the host's prompt (e.g. a pilot's landing) isn't drawn over the galaxy box
}

} // namespace GameLayer
} // namespace ME3Coop
