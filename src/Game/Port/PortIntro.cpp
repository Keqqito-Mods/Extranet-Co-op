#include "PortIntro.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <vector>

#include "Core/GameInfo.hpp"
#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Util/KeyNames.hpp"
#include "Util/Validation.hpp"
#include "GameState.hpp"
#include "PortGame.hpp"
#include "PortHooks.hpp"
#include "PortPlot.hpp"
#include "PortSave.hpp"
#include "PortScenes.hpp"
#include "PortSquad.hpp"
#include "PortWorld.hpp"

namespace ME3Coop {

using namespace Sdk;

// v0.19.13: the names and classes the detour compares for the squad screen (PortHooks.hpp; resolved by PortIntro::Tick).
namespace PortHooks {
std::atomic<uint32_t> g_finalizePartyName{ 0xFFFFFFFFu };
std::atomic<const void*> g_partySelectClass{ nullptr };
std::atomic<const void*> g_pcPartySelectClass{ nullptr };
void OnFinalizeParty(UObject* handler, void* parms) { PortIntro::Get().OnFinalizeParty(handler, parms); }
void OnPartyHandleEvent(UObject* handler, uint8_t command) { PortIntro::Get().OnHandleEvent(handler, command); }
} // namespace PortHooks

namespace {
std::string Lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}
const char* ProgressName(uint8_t p) {
    switch (p) {
    case IntroProgress::Loading: return "still loading the host's world";
    case IntroProgress::AtSquadScreen: return "ready";
    case IntroProgress::Launched: return "launched";
    default: return "joins after the launch";
    }
}
std::string Player(uint8_t slot) { return "Player " + std::to_string(slot + 1); }
// "hench_garrus" -> "Garrus"
std::string Pretty(std::string tag) {
    if (Lower(tag).rfind("hench_", 0) == 0) tag = tag.substr(6);
    if (!tag.empty()) tag[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(tag[0])));
    return tag.empty() ? std::string("-") : tag;
}
// v0.21.381 (L12 of the user's session of 27 Dec: "launched the mission with Humanmale and Turian"): the squad table's names (Kaidan, Garrus)
std::string PlayerName(const std::string& tag) {
    const std::string t = Lower(tag);
    for (const auto& s : PortGame::SquadTable())
        for (const char* k : s.tags) if (k && t == k) return s.name;
    return Pretty(tag);
}
std::string PrettySquad(const std::string& t1, const std::string& t2) {   // for the lines players read: a one-pick squad names only its one
    return t2.empty() ? PlayerName(t1) : PlayerName(t1) + " and " + PlayerName(t2);
}
constexpr double kResendMs = 5000.0;
constexpr double kStartWithoutAfterMs = 30000.0;
constexpr double kClientStaleMs = 20000.0;      // no SquadScreen repeat for this long: the host's screen is gone
constexpr double kCoverAfterLaunchMs = 30000.0;
constexpr double kConfirmWaitMs = 10000.0;   // v0.21.115 (ME2): the longest our own screen's confirm waits for it to be ready
constexpr float kLeftBehindDistance = 25000.0f;   // v0.21.64 (ME1 H5): PortSquad ignores a client position this far from Shepard
constexpr const char* kSquadScreenLevel = "BioH_SelectGUI";   // ME2's squad screen level; ME1's worlds don't list it
constexpr double kOpenStreamWaitMs = 20000.0;
constexpr double kOpenOwnScreenMs = 1500.0;     // v0.19.19: after the level shows, wait this long for a screen it opens itself
constexpr double kLaunchCloseMs = 3000.0;       // v0.19.19: a confirmed launch counts this long after the confirm at the latest
constexpr double kClientCoverMaxMs = 900000.0;  // v0.19.19: a client's cover never stays up longer than 15 min
}

PortIntro& PortIntro::Get() {
    static PortIntro instance;
    return instance;
}

void PortIntro::Initialize() {
    NetManager& net = NetManager::Get();
    net.RegisterHandler(PacketType::IntroState, [this](uint8_t, const uint8_t* d, size_t) {
        IntroStatePacket p; memcpy(&p, d, sizeof(p));
        if (NetManager::Get().IsClient()) HandleState(p);
    });
    net.RegisterHandler(PacketType::IntroReady, [this](uint8_t slot, const uint8_t* d, size_t) {
        IntroReadyPacket p; memcpy(&p, d, sizeof(p));
        if (NetManager::Get().IsHost()) HandleReady(slot, p);
    });
}

void PortIntro::OnSessionEnded() {
    m_host = HostState::Idle;
    m_handler = nullptr;
    for (auto& p : m_progress) p = IntroProgress::GaveUp;
    for (bool& r : m_reported) r = false;
    m_held = m_startWithout = m_canStartWithout = m_launchSeen = m_forcedHold = false;
    m_heldMembers[0] = m_heldMembers[1] = -1;
    m_client = ClientState::Idle;
    m_sentProgress = 0xFF;
    m_haveParty = false;
    m_line.clear();
    m_cover = false;
}

bool PortIntro::ResolveHooks() {
    if (PortHooks::g_finalizePartyName.load() != 0xFFFFFFFFu && PortHooks::g_partySelectClass.load() && m_haveTag) return true;
    const double now = EngineBridge::NowMs();
    if (now < m_nextResolveMs) return false;
    m_nextResolveMs = now + 2000.0;   // a name not in the pools yet costs a whole walk
    EngineBridge& eb = EngineBridge::Get();
    if (PortHooks::g_finalizePartyName.load() == 0xFFFFFFFFu) {
        FNameRaw n{};
        if (eb.FindName("FinalizeParty", n)) PortHooks::g_finalizePartyName.store(n.Index);
    }
    if (!m_haveTag) m_haveTag = eb.FindName("PartySelect", m_panelTag);
    if (!PortHooks::g_partySelectClass.load()) {
        if (UClass* c = eb.FindClass("BioSFHandler_PartySelection")) {
            PortHooks::g_pcPartySelectClass.store(eb.FindClass("BioSFHandler_PCPartySelection"));   // ME1's PC screen
            PortHooks::g_partySelectClass.store(c);
            Log("PortIntro: watching the squad selection screen (BioSFHandler_PartySelection.FinalizeParty / HandleEvent)");
        }
    }
    return PortHooks::g_finalizePartyName.load() != 0xFFFFFFFFu && PortHooks::g_partySelectClass.load() && m_haveTag;
}

UObject* PortIntro::GuiManager() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    if (!pc || !eb.IsLiveObject(pc)) return nullptr;
    Parms::ObjectReturn r{};
    if (!eb.Call(pc, "GetScaleFormManager", "PlayerController", &r) || !r.ReturnValue) return nullptr;
    UObject* mgr = static_cast<UObject*>(r.ReturnValue);
    return eb.IsA(mgr, "MassEffectGuiManager") ? mgr : nullptr;
}

// The game's own test (BioSeqAct_ShowPartySelectionGUI.UpdateOp): the GUI manager has a panel tagged 'PartySelect'.
UObject* PortIntro::OpenScreen() {
    if (!m_haveTag) return nullptr;
    EngineBridge& eb = EngineBridge::Get();
    UObject* mgr = GuiManager();
    if (!mgr) return nullptr;
    Parms::GetPanelByTag g{ m_panelTag, nullptr };
    if (!eb.Call(mgr, "GetPanelByTag", "BioSFManager", &g) || !g.ReturnValue) return nullptr;
    UObject* panel = static_cast<UObject*>(g.ReturnValue);
    Parms::ObjectReturn h{};
    if (!eb.Call(panel, "GetDefaultHandler", "BioSFPanel", &h) || !h.ReturnValue) return nullptr;
    UObject* handler = static_cast<UObject*>(h.ReturnValue);
    if (!eb.IsA(handler, "BioSFHandler_PartySelection") || eb.IsPendingKill(handler)) return nullptr;
    return handler;
}

void PortIntro::ProbeShow(const char* why) {
    EngineBridge& eb = EngineBridge::Get();
    if (UObject* h = OpenScreen()) {   // v0.19.19 (WORKLIST_2026-10-28 item 1): never a second screen
        m_openCheckMs = EngineBridge::NowMs() + 2000.0;
        Log(std::string("PortIntro: cooptest intro open (") + why + "): a squad screen is up already (" + eb.NameWithNumber(h) +
            "); ShowPartySelect not called; again in 2 s");
        return;
    }
    UObject* mgr = GuiManager();
    Parms::ShowPartySelect sp{};
    const bool ok = mgr && eb.Call(mgr, "ShowPartySelect", "MassEffectGuiManager", &sp);
    m_openCheckMs = EngineBridge::NowMs() + 2000.0;
    Log(std::string("PortIntro: cooptest intro open (") + why + "): ShowPartySelect " + (ok ? "called" : "FAILED") + "; " + DescribeScreen() +
        "; again in 2 s");
}

std::string PortIntro::DescribeScreen() {
    if (!m_haveTag) return "no 'PartySelect' name";
    EngineBridge& eb = EngineBridge::Get();
    UObject* mgr = GuiManager();
    if (!mgr) return "no GUI manager";
    Parms::GetPanelByTag g{ m_panelTag, nullptr };
    if (!eb.Call(mgr, "GetPanelByTag", "BioSFManager", &g) || !g.ReturnValue) return "no 'PartySelect' panel";
    UObject* panel = static_cast<UObject*>(g.ReturnValue);
    Parms::ObjectReturn h{};
    if (!eb.Call(panel, "GetDefaultHandler", "BioSFPanel", &h) || !h.ReturnValue) return "panel " + eb.NameWithNumber(panel) + " has no handler";
    UObject* handler = static_cast<UObject*>(h.ReturnValue);
    if (OpenScreen() == handler) return "the screen is up: " + eb.NameWithNumber(handler);
    return "panel " + eb.NameWithNumber(panel) + "'s handler is " + eb.NameWithNumber(handler) + " (" + eb.Name(eb.ClassOf(handler)) +
           (eb.IsPendingKill(handler) ? ", pending kill" : "") + "), not a squad screen";
}

std::string PortIntro::MemberTag(UObject* handler, int index) {
    if (!handler || index < 0) return {};
    auto& infos = Field<TArray<uint8_t>>(handler, PartySelect_MemberInfo);
    if (!infos.Data || index >= infos.Count || infos.Count > 64) return {};
    const uint8_t* e = infos.Data + static_cast<size_t>(index) * PartyMemberInfo_Stride;
    return EngineBridge::Get().FNameToString(*reinterpret_cast<const FNameRaw*>(e + PartyMemberInfo_Tag));
}

bool PortIntro::EveryoneReady(std::string* who) const {
    NetManager& net = NetManager::Get();
    // v0.21.143 (me2-qa 003292, BioP_N7DriveBy by open: the host's save for clients was refused the whole time its squad screen
    // was up, the client could only come by that save, and the confirm was held for it for 15 min): a player still loading our
    // world while our save for clients isn't made yet follows after the launch, so the confirm doesn't wait for it
    const bool saveWaits = PortSave::Get().HostSaveWaiting();
    bool all = true;
    for (uint8_t s = 1; s < kMaxPlayers; ++s) {
        if (!net.IsSlotReady(s)) continue;
        const bool viaSave = m_reported[s] && m_progress[s] == IntroProgress::Loading && saveWaits;
        const bool ready = viaSave || (m_reported[s] && (m_progress[s] == IntroProgress::AtSquadScreen || m_progress[s] == IntroProgress::Launched ||
                                                         m_progress[s] == IntroProgress::GaveUp));
        all = all && ready;
        if (who) *who += (who->empty() ? "" : ", ") + Player(s) + " " +
                         (viaSave ? std::string("follows after the launch (it needs our save, which waits)")
                                  : m_reported[s] ? ProgressName(m_progress[s]) : "not answering yet");
    }
    return all;
}

// ---------------------------------------------------------------------------------------------------------------
// The hooks (ProcessEvent, game thread)
// ---------------------------------------------------------------------------------------------------------------
void PortIntro::OnHandleEvent(UObject* handler, uint8_t command) {
    // The screen's Flash commands: 1 = it initialised, 2 = a squad was chosen (the confirm box opens next).
    if (command != 1 && command != 2) return;
    EngineBridge& eb = EngineBridge::Get();
    const int m1 = Field<int32_t>(handler, PartySelect_Member1), m2 = Field<int32_t>(handler, PartySelect_Member2);
    UObject* open = command == 1 ? OpenScreen() : nullptr;
    if (command == 1) { m_openedHandler = handler; m_openedEpoch = eb.WorldEpoch(); m_openedMs = EngineBridge::NowMs(); }   // v0.21.115/.116
    Log("PortIntro: squad screen " + eb.NameWithNumber(handler) + ": HandleEvent(" + std::to_string(command) + ")" +
        (command == 1 ? std::string(" (opened)") : " (a squad was chosen; members before this call " + std::to_string(m1) + ", " + std::to_string(m2) + ")") +
        (open && open != handler ? " (a second squad screen: the GUI manager's is " + eb.NameWithNumber(open) + ")" : std::string()));
}

void PortIntro::OnFinalizeParty(UObject* handler, void* parms) {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    uint32_t& aPressed = *static_cast<uint32_t*>(parms);   // bAPressed is the first parameter in both games
    const int m1 = Field<int32_t>(handler, PartySelect_Member1), m2 = Field<int32_t>(handler, PartySelect_Member2);
    const std::string squad = Pretty(MemberTag(handler, m1)) + ", " + Pretty(MemberTag(handler, m2));
    if (m_releasing) {
        Log("PortIntro: FinalizeParty(" + std::string(aPressed ? "confirm" : "cancel") + ") by us on " + eb.NameWithNumber(handler) + " [" + squad + "]");
        if (aPressed && net.IsHost()) {
            m_launchTags[0] = MemberTag(handler, m1);
            m_launchTags[1] = MemberTag(handler, m2);
            m_launchSeen = true;
            m_launchHandler = handler;
            m_launchSeenMs = EngineBridge::NowMs();
        }
        return;
    }
    Log("PortIntro: the confirm box answered FinalizeParty(" + std::string(aPressed ? "confirm" : "cancel") + ") on " + eb.NameWithNumber(handler) +
        " [" + squad + "]");
    if (!aPressed) return;
    // v0.20.2 (ME1 WORKLIST_2026-10-27 item 3): the same member twice (ME1's "nothing picked" is members 0, 0) or an unset pick
    // isn't a squad: never held and replayed, the game decides on it as it is
    const std::string t1 = MemberTag(handler, m1), t2 = MemberTag(handler, m2);
    // v0.21.211 (ME2, me2-qa 003880: the Shadow Broker's ship, BioP_Exp1Lvl2-4): BioSeqAct_ShowPartySelectionOneGUI's screen takes one
    // squadmate (SetMaxHenchmen 1) and HandleEvent then sets member 2 to -1 itself (SFXGame.txt #19835): that is a whole squad there.
    // ME1's screen never does so (its "nothing picked" is 0, 0).
    const bool onePick = GameInfo::kGameId == 2 && m1 >= 0 && m2 == -1 && !t1.empty();
    if (net.IsHost() && m_host == HostState::Holding && !onePick && (m1 < 0 || m2 < 0 || m1 == m2 || t1.empty() || t2.empty() || Lower(t1) == Lower(t2))) {
        Log("PortIntro: the confirm [" + squad + "] (members " + std::to_string(m1) + ", " + std::to_string(m2) +
            ") isn't a squad of two: not held, passed to the game as it is");
        return;
    }
    if (net.IsHost() && m_host == HostState::Holding) {
        std::string who;
        if (m_startWithout || EveryoneReady(&who)) {   // the launch goes ahead
            m_held = false;
            m_launchTags[0] = MemberTag(handler, m1);
            m_launchTags[1] = MemberTag(handler, m2);
            m_launchSeen = true;
            m_launchHandler = handler;
            m_launchSeenMs = EngineBridge::NowMs();
            Log("PortIntro: the host's squad [" + squad + "] launches (" + (m_startWithout ? std::string("not waiting") : "everyone is ready: " + who) + ")");
            return;
        }
        m_handler = handler;
        m_heldMembers[0] = m1;
        m_heldMembers[1] = m2;
        if (!m_held) m_heldSinceMs = EngineBridge::NowMs();
        m_held = true;
        aPressed = 0;   // the game's own Cancel: the screen stays up and usable
        Log("PortIntro: held the host's squad [" + squad + "] until every player is ready (" + who + "); the confirm box was answered with Cancel");
        return;
    }
    if (net.IsClient() && m_client == ClientState::Watching) {
        aPressed = 0;
        const double now = EngineBridge::NowMs();
        if (now - m_refuseNoteMs > 3000.0) {
            m_refuseNoteMs = now;
            Log("PortIntro: our own squad confirm was refused (the host picks the squad; ours follows it at the host's launch)");
        }
        GameState::Get().SetStatus("The host picks the squad; yours follows it when the host launches.");
    }
}

void PortIntro::Confirm(UObject* handler, bool aPressed, const char* why) {
    EngineBridge& eb = EngineBridge::Get();
    Parms::FinalizeParty f{};
    f.bAPressed = aPressed ? 1u : 0u;
    m_releasing = true;
    const bool ok = eb.Call(handler, "FinalizeParty", "BioSFHandler_PartySelection", &f);
    m_releasing = false;
    Log(std::string("PortIntro: FinalizeParty(") + (aPressed ? "confirm" : "cancel") + ") " + (ok ? "called" : "FAILED") + " (" + why + ")");
}

// ---------------------------------------------------------------------------------------------------------------
// Host
// ---------------------------------------------------------------------------------------------------------------
void PortIntro::HostBegin(UObject* handler, const char* why) {
    EngineBridge& eb = EngineBridge::Get();
    m_host = HostState::Holding;
    m_handler = handler;
    m_hostEpoch = eb.WorldEpoch();
    m_hostSinceMs = EngineBridge::NowMs();
    m_nextResendMs = 0;
    for (auto& p : m_progress) p = IntroProgress::GaveUp;
    for (bool& r : m_reported) r = false;
    m_held = m_startWithout = m_canStartWithout = m_launchSeen = false;
    m_heldMembers[0] = m_heldMembers[1] = -1;
    m_launchHandler = nullptr;
    m_launchSeenMs = 0;
    m_launchTags[0].clear();
    m_launchTags[1].clear();
    auto& infos = Field<TArray<uint8_t>>(handler, PartySelect_MemberInfo);
    std::string list;
    for (int i = 0; infos.Data && i < std::min(infos.Count, 16); ++i) list += " " + MemberTag(handler, i);
    Log("PortIntro: host squad selection on " + eb.MapName() + " (" + why + "; " + std::to_string(infos.Count) + " squadmates:" + list +
        "); the confirm waits until every co-op player is ready");
}

void PortIntro::ReleaseHeld(const char* why) {
    EngineBridge& eb = EngineBridge::Get();
    m_held = false;
    if (!m_handler || !eb.IsLiveObject(m_handler) || eb.IsPendingKill(m_handler)) {
        Log(std::string("PortIntro: the held squad can't be released (") + why + "): the screen is gone");
        return;
    }
    if (m_heldMembers[0] >= 0 || m_heldMembers[1] >= 0) {   // the pick we held (the screen may have changed them since)
        Field<int32_t>(m_handler, PartySelect_Member1) = m_heldMembers[0];
        Field<int32_t>(m_handler, PartySelect_Member2) = m_heldMembers[1];
    }
    Log("PortIntro: releasing the held squad [" + Pretty(MemberTag(m_handler, m_heldMembers[0])) + ", " + Pretty(MemberTag(m_handler, m_heldMembers[1])) +
        "] (" + why + ")");
    Confirm(m_handler, true, why);
}

void PortIntro::StartWithout() {
    if (!NetManager::Get().IsHost() || m_host != HostState::Holding) { Log("PortIntro: start without them: no held squad selection here"); return; }
    m_startWithout = true;
    std::string who;
    EveryoneReady(&who);
    Log("PortIntro: the host starts without waiting (" + who + ")" + (m_held ? "" : "; its next confirm launches"));
}

void PortIntro::HostTick(double now) {
    NetManager& net = NetManager::Get();
    EngineBridge& eb = EngineBridge::Get();
    if (!net.IsHost()) { if (m_host != HostState::Idle) { m_host = HostState::Idle; m_line.clear(); } return; }
    if (m_host == HostState::Idle) {
        if (net.ConnectedClientCount() == 0 || !GameState::Get().Settings().introCoop.load()) return;
        if (UObject* h = OpenScreen()) {
            HostBegin(h, "players connected");
            IntroStatePacket pk{};
            pk.phase = IntroPhase::SquadScreen;
            net.Broadcast(CH_LOBBY, pk, true);
            m_nextResendMs = now + kResendMs;
        }
        return;
    }
    if (m_host == HostState::Launched) {
#if ME_GAME == 1
        // v0.21.64 (ME1 H5, me1-qa 001604-001608: the Normandy's airlock on Feros. Our launch ran LeaveNormandyViaAirlock and
        // HandleArrivalFromAirlock in this world, with no map change, so no save went out and the clients' players stayed
        // aboard, ~96000 units away). 8 s after a launch in the same world, a player whose position is that far from our
        // Shepard gets a fresh save of ours to load (the client waits for it: ClientTick).
        if (!m_leftBehindChecked && eb.WorldEpoch() == m_hostEpoch && now - m_hostSinceMs > 8000.0) {
            m_leftBehindChecked = true;
            APawn* shep = eb.PlayerPawn();
            std::string behind;
            for (uint8_t s = 1; shep && s < kMaxPlayers; ++s) {
                TransformSample ts;
                if (!net.IsSlotReady(s) || !PortSquad::Get().RemoteSample(s, now, ts)) continue;
                const FVector at(ts.pos[0], ts.pos[1], ts.pos[2]);
                if ((at - eb.Location(shep)).Size() > kLeftBehindDistance) behind += (behind.empty() ? "" : ", ") + Player(s);
            }
            if (!behind.empty()) {
                Log("PortIntro: 8 s after our launch in this world, " + behind + " is still far from our Shepard (left behind): saving for them");
                PortSave::Get().HostRequestSave(behind + " left behind by a launch with no map change");
            }
        }
#endif
        // v0.19.19: a squad screen still open in the same world (one left over) never starts a second selection
        if (eb.WorldEpoch() != m_hostEpoch || (now - m_hostSinceMs > 120000.0 && !OpenScreen())) { m_host = HostState::Idle; m_line.clear(); }
        return;
    }
    // Holding
    UObject* open = eb.WorldEpoch() == m_hostEpoch ? OpenScreen() : nullptr;
    // v0.19.19 (WORKLIST_2026-10-28 item 3, 000452/000453): the launch counts once its own screen is gone or 3 s after the
    // confirm, even while another squad screen is still up (two were open, so the clients were never told)
    const bool launched = m_launchSeen && (open != m_launchHandler || now - m_launchSeenMs > kLaunchCloseMs);
    if (launched && open)
        Log("PortIntro: the launch counts although a squad screen is still up (" + eb.NameWithNumber(open) +
            (open == m_launchHandler ? ": the launch's own, 3 s after the confirm)" : ": not the launch's)"));
    if (open && !launched) {
        m_handler = open;
        std::string who;
        const bool allReady = EveryoneReady(&who);
        const double held = now - m_hostSinceMs;
        m_canStartWithout = !allReady && !m_startWithout && held >= kStartWithoutAfterMs;
        if (now >= m_nextResendMs) {   // for players who joined or loaded since
            IntroStatePacket pk{};
            pk.phase = IntroPhase::SquadScreen;
            if (!net.IsSimulated()) net.Broadcast(CH_LOBBY, pk, true);
            m_nextResendMs = now + kResendMs;
        }
        if (m_launchSeen) { m_canStartWithout = false; m_line = "Launching your squad..."; return; }   // ME2: the screen closes from its op next
        if (m_held && (allReady || m_startWithout)) {
            ReleaseHeld(allReady ? ("every player is ready: " + who).c_str() : "the host started without them");
            m_line = "Launching your squad...";
            return;
        }
        const int secs = static_cast<int>(held / 1000.0);
        const std::string squad = m_held ? "Your squad (" + PrettySquad(MemberTag(open, m_heldMembers[0]), MemberTag(open, m_heldMembers[1])) + ") " : std::string();
        m_line = allReady ? std::string("Everyone is ready: confirm your squad.")
               : m_startWithout ? "Not waiting (" + who + "): confirm your squad; late players follow after the launch."
               : m_held ? squad + "launches when every player is ready: " + who + " (" + std::to_string(secs) + " s)."
                        : "Co-op players are getting ready: " + who + " (" + std::to_string(secs) + " s). Your confirm waits for them.";
        if (m_canStartWithout) m_line += " Not waiting: overlay (F11) -> Squad -> Start without them.";
        return;
    }
    // The screen closed (or the world changed).
    m_canStartWithout = false;
    m_held = false;
    IntroStatePacket pk{};
    if (m_launchSeen) {
        pk.phase = IntroPhase::Launch;
        CopyToField(pk.party[0], m_launchTags[0]);
        CopyToField(pk.party[1], m_launchTags[1]);
        Log("PortIntro: the host launched with [" + Pretty(m_launchTags[0]) + ", " + Pretty(m_launchTags[1]) + "]; told the clients");
        m_host = HostState::Launched;
        m_hostSinceMs = now;
        m_leftBehindChecked = false;
    } else {
        pk.phase = IntroPhase::Off;
        Log("PortIntro: the host's squad screen closed without a launch; told the clients");
        m_host = HostState::Idle;
    }
    if (!net.IsSimulated()) net.Broadcast(CH_LOBBY, pk, true);
    m_line.clear();
    m_handler = nullptr;
}

void PortIntro::HandleReady(uint8_t slot, const IntroReadyPacket& p) {
    if (slot == 0 || slot >= kMaxPlayers) return;
    const bool changed = !m_reported[slot] || m_progress[slot] != p.progress;
    m_progress[slot] = p.progress;
    m_reported[slot] = true;
    if (changed) Log("PortIntro: " + Player(slot) + " " + ProgressName(p.progress) + (m_host == HostState::Holding ? "" : " (no squad selection here now)"));
}

// ---------------------------------------------------------------------------------------------------------------
// Client
// ---------------------------------------------------------------------------------------------------------------
void PortIntro::SendProgress(uint8_t progress) {
    if (progress == m_sentProgress) return;
    m_sentProgress = progress;
    IntroReadyPacket p{};
    p.progress = progress;
    NetManager::Get().SendToHost(CH_LOBBY, p, true);
    Log(std::string("PortIntro: told the host we are ") + ProgressName(progress));
}

void PortIntro::HandleState(const IntroStatePacket& p) {
    const double now = EngineBridge::NowMs();
    m_lastStateMs = now;
    if (p.phase == IntroPhase::SquadScreen) {
        if (m_client == ClientState::Watching) return;
        m_client = ClientState::Watching;
        m_clientSinceMs = now;
        m_watchHostMap = Lower(PortWorld::Get().HostMap());
        m_clientEpoch = EngineBridge::Get().WorldEpoch();
        m_sentProgress = 0xFF;
        m_haveParty = false;
        m_cover = true;
        Log("PortIntro: the host is at squad selection; our screen is covered until it launches");
    } else if (p.phase == IntroPhase::Launch) {
        m_party[0] = SafeString(p.party[0]);
        m_party[1] = SafeString(p.party[1]);
        m_haveParty = true;
        m_hostLaunchMs = now;   // v0.21.116
        m_reconfirms = 0;
        Log("PortIntro: the host launched with [" + Pretty(m_party[0]) + ", " + Pretty(m_party[1]) + "]" +
            (m_client == ClientState::Idle ? std::string(" (we weren't watching its squad selection)") : std::string()));
        if (m_client == ClientState::Idle) return;
        ClientLaunch();
    } else if (m_client != ClientState::Idle) {
        Log("PortIntro: the host left squad selection without a launch");
        m_client = ClientState::Idle;
        m_cover = false;
        m_line.clear();
        m_sentProgress = 0xFF;
        GameState::Get().SetStatus("The host left squad selection.");
    }
}

// The host's launch: our own squad screen (if our Kismet opened one) gets the host's squad and is confirmed with it.
void PortIntro::ClientLaunch() {
    m_client = ClientState::Launched;
    m_leftBehindChecked = false;
    m_ownConfirmed = false;
    m_clientSinceMs = EngineBridge::NowMs();
    m_clientEpoch = EngineBridge::Get().WorldEpoch();
    m_line = "The host launched the mission with " + PrettySquad(m_party[0], m_party[1]) + ". You follow it in a moment.";
    m_confirmPending = false;
    if (UObject* own = OpenScreen()) {
        EngineBridge& eb = EngineBridge::Get();
        const bool opened = own == m_openedHandler && m_openedEpoch == eb.WorldEpoch();
        if (GameInfo::kGameId == 2 && (!opened || !eb.WorldSettled())) {   // v0.21.115 (002902)
            m_confirmPending = true;
            m_confirmPendingSinceMs = m_clientSinceMs;
            Log(std::string("PortIntro: our own squad screen ") + eb.NameWithNumber(own) + " is there but not ready (opened " + (opened ? "yes" : "no") +
                ", world settled " + (eb.WorldSettled() ? "yes" : "no") + "): its confirm with the host's squad waits (at most 10 s)");
        } else {
            ConfirmOwn(own, "the host's launch");
        }
    } else {
        Log("PortIntro: no squad screen of ours is up; the cover lifts with the next world");
    }
    SendProgress(IntroProgress::Launched);
}

void PortIntro::ConfirmOwn(UObject* own, const char* why) {
    {
        auto& infos = Field<TArray<uint8_t>>(own, PartySelect_MemberInfo);
        int idx[2] = { -1, -1 };
        for (int k = 0; k < 2; ++k)
            for (int i = 0; infos.Data && i < std::min(infos.Count, 64) && !m_party[k].empty(); ++i)
                if (Lower(MemberTag(own, i)) == Lower(m_party[k])) { idx[k] = i; break; }
        Field<int32_t>(own, PartySelect_Member1) = idx[0];
        Field<int32_t>(own, PartySelect_Member2) = idx[1];
        Log("PortIntro: our own squad screen is up: picking the host's squad (members " + std::to_string(idx[0]) + ", " + std::to_string(idx[1]) + ")");
        Confirm(own, true, why);
        m_ownConfirmed = true;
        m_ownConfirmMs = EngineBridge::NowMs();   // v0.21.116
        // v0.20.104 (ME1, the 8 Nov session's E1, X57): our own launch chain checks plot values the host's chain set ~1 s before
        // (REF_UNCWorldLoad's PMCheckState 5470): the host's arrived first, our chain took the "already done" branch into a
        // closed one-shot gate, and our loading movie and the opening movie never ran. The host's plot changes wait for our chain.
        if (GameInfo::kGameId == 1) PortPlot::Get().HoldForLaunch();
    }
}

// v0.19.53 (ME2, the 3 Nov session's E2: "Get host save" after the launch loaded the host's QuickSave made at squad selection,
// the game opened the squad screen again at 21:58:49, and nothing closed it: the host had launched 2 min before). While the
// host isn't at squad selection and is on another map than ours, a squad screen of ours is confirmed with the host's last
// launch (our game then loads the mission as the host's did).
void PortIntro::LateScreenTick(double now) {
    if (!m_haveParty || now - m_lateCheckMs < 1000.0) return;
    m_lateCheckMs = now;
    UObject* own = OpenScreen();
    if (!own || own == m_lateScreen) return;
    EngineBridge& eb = EngineBridge::Get();
    const std::string hostMap = Lower(PortWorld::Get().HostMap());
    if (hostMap.empty() || hostMap == Lower(eb.MapName())) return;   // the host may still choose here: its own state packet says so
    m_lateScreen = own;
    auto& infos = Field<TArray<uint8_t>>(own, PartySelect_MemberInfo);
    int idx[2] = { -1, -1 };
    for (int k = 0; k < 2; ++k)
        for (int i = 0; infos.Data && i < std::min(infos.Count, 64) && !m_party[k].empty(); ++i)
            if (Lower(MemberTag(own, i)) == Lower(m_party[k])) { idx[k] = i; break; }
    Field<int32_t>(own, PartySelect_Member1) = idx[0];
    Field<int32_t>(own, PartySelect_Member2) = idx[1];
    Log("PortIntro: our own squad screen came up after the host's launch (the host is on " + hostMap + "): picking the host's squad [" +
        Pretty(m_party[0]) + ", " + Pretty(m_party[1]) + "] (members " + std::to_string(idx[0]) + ", " + std::to_string(idx[1]) + ")");
    Confirm(own, true, "the host's earlier launch");
    m_line = "The host already launched the mission with " + PrettySquad(m_party[0], m_party[1]) + ". You follow it in a moment.";
}

// v0.21.116 (ME2, me2-qa 002905: our confirm at the host's launch went to BioSFHandler_PCPartySelection_0, then our world settled
// and our own chain opened BioSFHandler_PCPartySelection_1, which nothing confirmed; 002902: our screen's HandleEvent(1) came 3 ms
// after our confirm. Both times the screen stayed up and our squad kept Shepard alone, so the Tali claim was never swapped). A
// squad screen that opens after our last confirm, within 2 min of the host's launch on the host's map, while the host isn't
// choosing again, is confirmed with the host's squad 2 s after it opened (a world that settled; at most 3 per launch).
void PortIntro::ReopenTick(double now) {
    if (!m_haveParty || m_hostLaunchMs <= 0 || now - m_hostLaunchMs > 120000.0 || m_reconfirms >= 3) return;
    if (m_client == ClientState::Watching || m_confirmPending || m_openedMs <= m_ownConfirmMs || now - m_openedMs < 2000.0) return;
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.WorldSettled() || m_openedEpoch != eb.WorldEpoch()) return;
    const std::string hostMap = Lower(PortWorld::Get().HostMap());
    if (hostMap.empty() || hostMap != Lower(eb.MapName())) return;   // another map: LateScreenTick's case
    UObject* own = OpenScreen();
    if (!own || own != m_openedHandler) return;
    ++m_reconfirms;
    Log("PortIntro: our own squad screen " + eb.NameWithNumber(own) + " opened " + std::to_string(static_cast<int>((m_openedMs - m_hostLaunchMs) / 1000.0)) +
        " s after the host's launch, after our last confirm: confirmed again with the host's squad [" + Pretty(m_party[0]) + ", " + Pretty(m_party[1]) + "]");
    ConfirmOwn(own, "our screen opened again after the host's launch");
}

void PortIntro::ClientTick(double now) {
    NetManager& net = NetManager::Get();
    EngineBridge& eb = EngineBridge::Get();
    if (!net.IsClient()) { if (m_client != ClientState::Idle) { m_client = ClientState::Idle; m_cover = false; m_line.clear(); } return; }
    if (GameInfo::kGameId == 2) ReopenTick(now);   // v0.21.116
    if (m_client == ClientState::Idle) { LateScreenTick(now); return; }
    if (m_client == ClientState::Launched) {
        if (m_confirmPending) {   // v0.21.115 (ME2, 002902): our own screen's confirm, once it opened and our world settled
            UObject* own = OpenScreen();
            const bool late = now - m_confirmPendingSinceMs > kConfirmWaitMs;
            if (own && ((own == m_openedHandler && m_openedEpoch == eb.WorldEpoch() && eb.WorldSettled()) || late)) {
                m_confirmPending = false;
                char why[96];
                snprintf(why, sizeof why, "the host's launch, %s %.1f s later", late ? "not ready yet" : "our screen ready",
                         (now - m_confirmPendingSinceMs) / 1000.0);
                ConfirmOwn(own, why);
            } else if (!own && late) {
                m_confirmPending = false;
                Log("PortIntro: our own squad screen closed before its confirm (10 s after the host's launch); the cover lifts with the next world");
            }
        }
#if ME_GAME == 1
        // v0.21.64 (ME1 H5): the host's launch moved the host's party within this world (the Normandy's airlock), and we
        // weren't taken along: 5 s after it, far from the host's Shepard and with no squad screen of ours, we wait for the
        // save the host makes for us (HostTick, 8 s) and load it.
        if (!m_leftBehindChecked && !m_ownConfirmed && eb.WorldEpoch() == m_clientEpoch && now - m_clientSinceMs > 5000.0) {
            m_leftBehindChecked = true;
            APawn* me = eb.PlayerPawn();
            // v0.21.65 (001610: no line here, the client stayed aboard): on the Normandy the host's Shepard on our screen is the
            // host body (PortGame::HostBody, ME1 F3), not LocalShepard (our own hidden Shepard, still beside us)
            APawn* body = PortGame::HostBody();
            APawn* host = body && eb.IsLiveObject(body) ? body : PortSquad::Get().LocalShepard();
            const float d = (me && host && me != host) ? (eb.Location(me) - eb.Location(host)).Size() : 0.0f;
            Log("PortIntro: 5 s after the host's launch: " + std::to_string(static_cast<int>(d)) + " units from the host's Shepard (" +
                (host ? eb.NameWithNumber(host) : std::string("none")) + (host == body ? ", the host body" : "") + ")");
            if (d > kLeftBehindDistance) {
                Log("PortIntro: 5 s after the host's launch we are " + std::to_string(static_cast<int>(d)) + " units from its Shepard in the same world (left behind): we load the host's next save");
                PortSave::Get().AwaitHostSave("the host's launch (you were left behind)");
                m_line = "The host's squad left from here: you follow it by its save in a moment.";
            }
        }
#endif
        // v0.20.104 (ME1): the mission goes on in this map once our own squad screen closed (the cover hid the launch movie)
        const bool ownClosed = GameInfo::kGameId == 1 && m_ownConfirmed && eb.WorldEpoch() == m_clientEpoch &&
                               now - m_clientSinceMs > 500.0 && !OpenScreen();
        // v0.21.214 (ME2, me2-qa 003896: the cover hid the whole approach film, 30 s): a film or cutscene of our own plays in this map now
        const bool ownFilm = GameInfo::kGameId == 2 && m_ownConfirmed && !m_confirmPending && eb.WorldEpoch() == m_clientEpoch && now - m_clientSinceMs > 1000.0 &&
                             !OpenScreen() && (eb.CurrentGameMode() == 8 || PortScenes::Get().OurCinematicPlaying(nullptr));
        if (ownFilm || ownClosed || eb.WorldEpoch() != m_clientEpoch || now - m_clientSinceMs > kCoverAfterLaunchMs) {
            if (!ownFilm && ownClosed) m_ownScreenClosedMs = now;
            Log(std::string("PortIntro: cover lifted (") + (ownFilm ? "our own film or scene plays" : ownClosed ? "our own squad screen closed; the mission goes on in this map" :
                eb.WorldEpoch() != m_clientEpoch ? "a new world" : "30 s after the launch") + ")");
            m_ownConfirmed = false;
            m_confirmPending = false;
            m_client = ClientState::Idle;
            m_cover = false;
            m_line.clear();
            m_sentProgress = 0xFF;
        }
        return;
    }
    // Watching
    if (now - m_lastStateMs > kClientStaleMs && !net.IsSimulated()) {
        Log("PortIntro: the host stopped saying it is at squad selection (20 s); cover lifted");
        m_client = ClientState::Idle;
        m_cover = false;
        m_line.clear();
        m_sentProgress = 0xFF;
        return;
    }
    const std::string hostMap = Lower(PortWorld::Get().HostMap());
    // v0.19.19 (WORKLIST_2026-10-28 item 3): safety nets for a launch that never reached us: the host's map changed since the
    // cover went up, or the cover has been up 15 min
    const bool hostMoved = !m_watchHostMap.empty() && !hostMap.empty() && hostMap != m_watchHostMap;
    if ((hostMoved || now - m_clientSinceMs > kClientCoverMaxMs) && !net.IsSimulated()) {
        Log(std::string("PortIntro: cover lifted (") +
            (hostMoved ? "the host is on " + hostMap + " now, not " + m_watchHostMap : std::string("15 min at squad selection")) + ")");
        m_client = ClientState::Idle;
        m_cover = false;
        m_line.clear();
        m_sentProgress = 0xFF;
        return;
    }
    const bool sameMap = hostMap.empty() || hostMap == Lower(eb.MapName());
    const bool ready = eb.InGame() && !PortSave::Get().AwaitingHostSave() && sameMap && now >= m_notReadyUntilMs;
    SendProgress(ready ? IntroProgress::AtSquadScreen : IntroProgress::Loading);
    const bool own = OpenScreen() != nullptr;
    m_line = std::string("The host is choosing the squad for the mission. ") +
             (ready ? "You're ready; the host launches when everyone is." : "Getting to the host's world first...") +
             (own ? " Your own squad screen follows the host's pick." : "") +
             // v0.19.113 (the user's 6 Nov decision, as ME3 v0.18.74): the squad menu works here, so points go through the host
             " " + KeyName(GameState::Get().Settings().keySquadMenu.load()) + ": your squadmate's abilities (points go through the host).";
}

// ---------------------------------------------------------------------------------------------------------------
void PortIntro::Tick() {
    if (!ResolveHooks()) return;
    const double now = EngineBridge::NowMs();
    if (now < m_nextCheckMs) return;
    m_nextCheckMs = now + 1000.0;   // GetPanelByTag + GetDefaultHandler: three calls a second
    if (!EngineBridge::Get().InGame()) return;
    if (m_openWaiting) {   // cooptest intro open: its level streaming in
        const int state = EngineBridge::Get().StreamingLevelState(kSquadScreenLevel);
        // v0.19.19 (WORKLIST_2026-10-28 item 1): a freshly shown level can open its own screen (000447/000452: a second one
        // 6 ms after ours); give it 1.5 s and show ours only if none came
        if (state == 2 && m_openVisibleMs <= 0) m_openVisibleMs = now;
        const bool settled = state == 2 && now - m_openVisibleMs >= kOpenOwnScreenMs;
        UObject* own = settled ? OpenScreen() : nullptr;
        if (own) {
            m_openWaiting = false;
            m_openCheckMs = now + 2000.0;
            Log(std::string("PortIntro: cooptest intro open: ") + kSquadScreenLevel + " is visible and opened its own squad screen (" +
                EngineBridge::Get().NameWithNumber(own) + "); ShowPartySelect not called");
        } else if (settled || now - m_openSinceMs > kOpenStreamWaitMs) {
            m_openWaiting = false;
            const std::string why = std::string(kSquadScreenLevel) + (state == 2 ? " visible after " : " still not visible (state " + std::to_string(state) + ") after ") +
                                    std::to_string(static_cast<int>((now - m_openSinceMs) / 1000.0)) + " s";
            ProbeShow(why.c_str());
        }
    }
    if (m_openCheckMs > 0 && now >= m_openCheckMs) {
        m_openCheckMs = 0;
        Log("PortIntro: cooptest intro open, 2 s later: " + DescribeScreen());
    }
    HostTick(now);
    ClientTick(now);
}

void PortIntro::FillSnapshot(GameSnapshot& s) const {
    if (!m_line.empty()) s.introLine = m_line;
    s.introCover = s.introCover || m_cover;
    s.introStartWithout = m_canStartWithout;
}

// ---------------------------------------------------------------------------------------------------------------
// cooptest intro (single-PC tests; Logs\<Mod>.probe.txt)
// ---------------------------------------------------------------------------------------------------------------
void PortIntro::Probe(const std::string& args) {
    std::istringstream in(args);
    std::string cmd, a, b;
    in >> cmd >> a >> b;
    cmd = Lower(cmd);
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    if (!ResolveHooks()) { Log("PortIntro: cooptest intro: the squad screen's class or names aren't loaded yet (retry in 2 s)"); return; }
    if (cmd == "open") {   // the game's squad selection without the galaxy map (MassEffectGuiManager.ShowPartySelect)
        if (!GuiManager()) { Log("PortIntro: cooptest intro open: no MassEffectGuiManager"); return; }
        if (UObject* h = OpenScreen()) { Log("PortIntro: cooptest intro open: the screen is up already: " + eb.NameWithNumber(h)); return; }
        // v0.19.17 (WORKLIST_2026-10-27 item 1): ME2's screen is a movie (GUI_SF_TeamSelect.TeamSelect) kept loaded by the
        // streamed level BioH_SelectGUI (BioP_Global's `stream_henchselect` state); ShowPartySelect alone made no screen on
        // the Normandy. When this world lists that level, show it first and open the screen once it is visible (Tick).
        const int state = Lower(a) == "nostream" ? -2 : eb.StreamingLevelState(kSquadScreenLevel);
        if (state == 0 || state == 1) {
            FNameRaw n{};
            Parms::UpdateLevelStreaming u{ n, 1u, 1u, 0u };
            const bool called = eb.StreamingLevelName(kSquadScreenLevel, u.PackageName) &&   // v0.19.18: the world's own name
                                eb.Call(eb.PC(), "ClientUpdateLevelStreamingStatus", "PlayerController", &u);
            m_openWaiting = called;
            m_openSinceMs = EngineBridge::NowMs();
            m_openVisibleMs = 0;
            Log(std::string("PortIntro: cooptest intro open: ") + kSquadScreenLevel + " is " + (state == 0 ? "not loaded" : "loaded, not visible") +
                (called ? "; streaming it in first (the screen opens when it is visible, up to 20 s)" : "; streaming it in FAILED, opening anyway"));
            if (!called) ProbeShow("its level couldn't be streamed");
            return;
        }
        ProbeShow(state == 2 ? "its level is visible" : state == -2 ? "nostream" : "this world doesn't list BioH_SelectGUI");
        return;
    }
    UObject* h = OpenScreen();
    if (cmd.empty() || cmd == "state") {
        std::string who;
        const bool all = EveryoneReady(&who);
        Log(std::string("PortIntro: cooptest intro: screen ") + (h ? eb.NameWithNumber(h) : std::string("not up")) +
            "; host " + (m_host == HostState::Idle ? "idle" : m_host == HostState::Holding ? "holding" : "launched") +
            (m_held ? " (a confirm held)" : "") + (m_startWithout ? " (not waiting)" : "") + "; players: " + (who.empty() ? "none" : who) +
            (all ? " (all ready)" : "") + "; client " + (m_client == ClientState::Idle ? "idle" : m_client == ClientState::Watching ? "watching" : "launched") +
            (m_cover ? " (covered)" : ""));
        if (h) {
            auto& infos = Field<TArray<uint8_t>>(h, PartySelect_MemberInfo);
            std::string list;
            for (int i = 0; infos.Data && i < std::min(infos.Count, 16); ++i) list += " " + std::to_string(i) + ":" + MemberTag(h, i);
            Log("PortIntro:   squadmates:" + list + "; members now " + std::to_string(Field<int32_t>(h, PartySelect_Member1)) + ", " +
                std::to_string(Field<int32_t>(h, PartySelect_Member2)));
        }
        return;
    }
    if (cmd == "hold") {   // sim host: begin the hold now (as if players had been connected when the screen opened)
        if (!net.IsHost()) { Log("PortIntro: cooptest intro hold: host only (sim host 1)"); return; }
        if (!h) { Log("PortIntro: cooptest intro hold: no squad screen up (cooptest intro open)"); return; }
        HostBegin(h, "cooptest");
        Log("PortIntro: cooptest intro hold: `cooptest intro ready 2` makes Player 2 ready, `cooptest intro confirm` is the confirm box's A");
        return;
    }
    if (cmd == "ready") {   // sim host: Player 2's IntroReady (2 ready, 1 loading, 0 gave up)
        if (!net.IsHost() || !net.IsSimulated()) { Log("PortIntro: cooptest intro ready: needs `sim host 1`"); return; }
        IntroReadyPacket p{};
        p.progress = static_cast<uint8_t>(a.empty() ? IntroProgress::AtSquadScreen : std::atoi(a.c_str()));
        std::vector<uint8_t> bytes(sizeof(p));
        memcpy(bytes.data(), &p, sizeof(p));
        std::string why;
        if (!net.InjectPacket(1, bytes, why)) Log("PortIntro: cooptest intro ready refused: " + why);
        return;
    }
    if (cmd == "without") { StartWithout(); return; }
    if (cmd == "notready") {   // client (two copies): report "still loading" for <s> seconds, to see the host's hold
        const double s = a.empty() ? 60.0 : std::max(0.0, std::atof(a.c_str()));
        m_notReadyUntilMs = EngineBridge::NowMs() + s * 1000.0;
        Log("PortIntro: cooptest intro notready: we report 'still loading' at the host's squad selection for " + std::to_string(static_cast<int>(s)) + " s");
        return;
    }
    if (cmd == "confirm" || cmd == "cancel") {   // the confirm box's A / B (goes through our hook like the box's answer)
        if (!h) { Log("PortIntro: cooptest intro " + cmd + ": no squad screen up"); return; }
        // v0.20.2 (ME1 WORKLIST_2026-10-27 item 3): `confirm <tag|index> <tag|index>` picks those two first; with none given and
        // no squad of two on the screen (ME1's nothing-picked is 0, 0), the first two different squadmates that aren't Shepard
        // ("Human..." tags)
        auto& infos = Field<TArray<uint8_t>>(h, PartySelect_MemberInfo);
        const int count = infos.Data ? std::min(infos.Count, 16) : 0;
        auto pick = [&](const std::string& want) {
            if (want.empty()) return -1;
            for (int i = 0; i < count; ++i)
                if (Lower(MemberTag(h, i)) == Lower(want)) return i;
            char* end = nullptr;
            const long i = std::strtol(want.c_str(), &end, 10);
            return (end && *end == 0 && i >= 0 && i < count) ? static_cast<int>(i) : -1;
        };
        if (cmd == "confirm") {
            int m1 = Field<int32_t>(h, PartySelect_Member1), m2 = Field<int32_t>(h, PartySelect_Member2);
            const bool given = !a.empty();
            // v0.20.3 (ME1 WORKLIST_2026-10-27c item 3): the same one twice is refused here (the game takes such a confirm and
            // closes the screen without a launch); `confirm <a> <a> force` still sends it, to test the hold's check.
            std::string force;
            in >> force;
            const bool forced = Lower(force) == "force";
            if (given) { m1 = pick(a); m2 = pick(b); }
            if (!given && (m1 < 0 || m2 < 0 || m1 == m2)) {
                m1 = m2 = -1;
                for (int i = 0; i < count; ++i) {
                    if (Lower(MemberTag(h, i)).rfind("human", 0) == 0) continue;
                    if (m1 < 0) m1 = i;
                    else if (m2 < 0 && Lower(MemberTag(h, i)) != Lower(MemberTag(h, m1))) m2 = i;
                }
            }
            const bool one = GameInfo::kGameId == 2 && given && b.empty() && m1 >= 0;   // v0.21.211: `confirm <tag>` on a one-pick screen
            if (!one && (m1 < 0 || m2 < 0 || (m1 == m2 && !forced))) {
                Log("PortIntro: cooptest intro confirm" + (given ? " " + a + " " + b : std::string()) + ": no two different squadmates (" +
                    std::to_string(count) + " on the screen; `cooptest intro state` lists them" +
                    (given && m1 >= 0 && m1 == m2 ? "; the same one twice needs `force`: the game closes the screen without a launch" : "") + ")");
                return;
            }
            Field<int32_t>(h, PartySelect_Member1) = m1;
            Field<int32_t>(h, PartySelect_Member2) = m2;
            Log("PortIntro: cooptest intro confirm: members " + std::to_string(m1) + ", " + std::to_string(m2) + " [" + Pretty(MemberTag(h, m1)) + ", " +
                Pretty(MemberTag(h, m2)) + "]" + (given ? "" : " (picked by us)"));
        }
        Parms::FinalizeParty f{};
        f.bAPressed = cmd == "confirm" ? 1u : 0u;
        const bool ok = eb.Call(h, "FinalizeParty", "BioSFHandler_PartySelection", &f);
        Log("PortIntro: cooptest intro " + cmd + ": FinalizeParty " + (ok ? "called" : "FAILED") + "; after our hook bAPressed was " + std::to_string(f.bAPressed));
        return;
    }
    if (cmd == "screen" || cmd == "launch" || cmd == "off") {   // sim client: the host's IntroState
        if (!net.IsClient() || !net.IsSimulated()) { Log("PortIntro: cooptest intro " + cmd + ": needs `sim client 1`"); return; }
        IntroStatePacket p{};
        p.phase = cmd == "screen" ? IntroPhase::SquadScreen : cmd == "launch" ? IntroPhase::Launch : IntroPhase::Off;
        if (cmd == "launch") { CopyToField(p.party[0], a); CopyToField(p.party[1], b); }
        std::vector<uint8_t> bytes(sizeof(p));
        memcpy(bytes.data(), &p, sizeof(p));
        std::string why;
        if (!net.InjectPacket(0, bytes, why)) Log("PortIntro: cooptest intro " + cmd + " refused: " + why);
        return;
    }
    Log("PortIntro: cooptest intro [state | open [nostream] | hold | ready <2|1|0> | without | confirm [m1 [m2 [force]]] | cancel | screen | launch <tag> [tag] | off | notready <s>]");
}

} // namespace ME3Coop
