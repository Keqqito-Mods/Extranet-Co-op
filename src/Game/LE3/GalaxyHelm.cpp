#include "GalaxyHelm.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <unordered_map>
#include <vector>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Util/Validation.hpp"
#include "CoopHud.hpp"
#include "GalaxyView.hpp"
#include "EngineBridge.hpp"
#include "GameState.hpp"
#include "KismetSync.hpp"
#include "PlotSync.hpp"
#include "WorldSync.hpp"

namespace ME3Coop {

using namespace Sdk;

// v0.18.128 (step 4): one ship. Its place on the map is plot int 10164 (the map level) and floats 10041/10042 (the position),
// found by QA's plotwatch (001129-001141); fuel and credits are the inventory's (ASFXInventoryManager CurrentFuel, Credits).
namespace {
constexpr int32_t kPlotMapLevel = 10164, kPlotShipX = 10041, kPlotShipY = 10042;
// v0.18.129 (QA 001202: the host's map opened in Aralakh at Nith's coordinates): the cluster/system/planet ids 10161-10163
// (the place ids QA's plotwatch showed: orbit writes 10161/10162, 001148/001162) go too, copied as they are
constexpr int32_t kPlotPlace[3] = { 10161, 10162, 10163 };
UObject* Inventory() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pawn = eb.PC() ? Field<UObject*>(eb.PC(), Controller_Pawn) : nullptr;
    UObject* inv = pawn && eb.IsLiveObject(pawn) ? Field<UObject*>(pawn, Pawn_InvManager) : nullptr;
    return inv && eb.IsLiveObject(inv) && eb.IsA(inv, "SFXInventoryManager") ? inv : nullptr;
}
int32_t PlotInt(int32_t i) {
    UObject* t = PlotSync::Get().PlotTable();
    Parms::PlotGetInt g{ i, 0 };
    return t && EngineBridge::Get().Call(t, "GetInt", "BioGlobalVariableTable", &g) ? g.ReturnValue : 0;
}
float PlotFloat(int32_t i) {
    UObject* t = PlotSync::Get().PlotTable();
    Parms::PlotGetFloat g{ i, 0.0f };
    return t && EngineBridge::Get().Call(t, "GetFloat", "BioGlobalVariableTable", &g) ? g.ReturnValue : 0.0f;
}
void SetPlotInt(int32_t i, int32_t v) {
    if (UObject* t = PlotSync::Get().PlotTable()) { Parms::PlotSetInt s{ i, v, 1u }; EngineBridge::Get().Call(t, "SetInt", "BioGlobalVariableTable", &s); }
}
void SetPlotFloat(int32_t i, float v) {
    if (UObject* t = PlotSync::Get().PlotTable()) { Parms::PlotSetFloat s{ i, v, 1u }; EngineBridge::Get().Call(t, "SetFloat", "BioGlobalVariableTable", &s); }
}
uint32_t HashLowerPath(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return Fnv1a32(s.c_str());
}
// v0.21.2 (QA 001200: Zion read "scanned no" on the host's reopened map after the host ran a client's scan with its own map closed):
// a system's planets and finds reach the save record only through SFXSystem.SetSaveData (SFXGame.txt #47066, native; the game calls
// it from SetReaperAlertLevel and ObjectLeft, i.e. when the pilot leaves the system) and the map reloads that record when it opens
// (LoadSaveData, native). The host never left the system, so after running a client's scan or find it writes the record itself.
bool SaveSystemOf(UObject* o) {
    EngineBridge& eb = EngineBridge::Get();
    for (int i = 0; o && i < 4; ++i, o = Field<UObject*>(o, Object_Outer)) {
        if (!eb.IsLiveObject(o)) return false;
        if (eb.IsA(o, "SFXSystem")) { Parms::NoParms np{}; return eb.Call(o, "SetSaveData", "SFXSystem", &np); }
    }
    return false;
}
}   // namespace

namespace {
// EGameModes 11 Galaxy, 12 Orbital, 13 MultiLand (SFXGame.txt SFXGameModeManager.IsInAnInteractiveGalaxyMode)
bool InGalaxyMode() { const int m = EngineBridge::Get().CurrentGameMode(); return m >= 11 && m <= 13; }
constexpr double kClosedForMs = 3000.0;      // the map's own transitions pass through the cinematic mode (QA 001120)
constexpr double kNeverOpenedMs = 30000.0;   // a granted helm whose map never opened is given back
constexpr double kAskWaitMs = 10000.0;       // client: an unanswered request is over
// v0.21.7 (G1): the CIC's landing notice (E:\ME LE 3 DUMP\BioD_Nor_203CIC.txt #1370, sEvent PlanetLanding): its chain is
// SeqAct_Log_7 -> Gate_7 -> BioToggleCinematicMode_9 -> SetBool_0 -> SFXSeqAct_CloseGalaxyMap_0 -> BioSeqAct_PMExecuteTransition_4
// (82) -> NonLanding_Selection (Load Map)
const char* const kLandingEvent = "BioD_Nor_203CIC.TheWorld.PersistentLevel.Main_Sequence.GalaxyMap.BioSeqEvt_GalaxyMap_5";
// v0.21.43 (me3-qa 002032): the galaxy map's own "Preload chunks for potential war room dialogs after the GM"
// (E:\ME LE 3 DUMP\BioD_Nor_203CIC.txt #3718 Handle_WarRoom_Streaming, its In -> #3665 SeqEvent_SequenceActivated_0)
const char* const kWarRoomPreloadEvent =
    "BioD_Nor_203CIC.TheWorld.PersistentLevel.Main_Sequence.GalaxyMap.Handle_WarRoom_Streaming.SeqEvent_SequenceActivated_0";
const char* const kWarRoomPreloadSeq = "BioD_Nor_203CIC.TheWorld.PersistentLevel.Main_Sequence.GalaxyMap.Handle_WarRoom_Streaming";
constexpr double kPreloadMaxMs = 20000.0;
}

GalaxyHelm& GalaxyHelm::Get() {
    static GalaxyHelm instance;
    return instance;
}

void GalaxyHelm::Initialize() {
    // v0.18.127 (step 3): a pilot's finds and scans for the host to check and run; the answer to the pilot
    NetManager::Get().RegisterHandler(PacketType::GalaxyAction, [this](uint8_t slot, const uint8_t* d, size_t) {
        if (!NetManager::Get().IsHost() || slot == 0) return;
        GalaxyActionPacket p; memcpy(&p, d, sizeof(p));
        HostAction(slot, p);
    });
    NetManager::Get().RegisterHandler(PacketType::GalaxyActionResult, [this](uint8_t, const uint8_t* d, size_t) {
        if (!NetManager::Get().IsClient()) return;
        GalaxyActionResultPacket r; memcpy(&r, d, sizeof(r));
        if (r.op == GalaxyActionOp::Land) {           // v0.21.14 (G1)
            static const char* lc[4] = { "accepted", "declined", "busy", "failed" };
            const unsigned k = static_cast<unsigned>(r.result);
            Log(std::string("GalaxyHelm: the host's answer to our landing #") + std::to_string(r.requestId) + ": " + (k < 4 ? lc[k] : "?"));
            ClientLandAnswer(r);
            return;
        }
        // v0.18.128 (step 4): requestId 0 with op Travel is the host's fuel at the grant (one ship)
        if (r.op == GalaxyActionOp::Travel && r.requestId == 0) {
            if (UObject* inv = Inventory()) {
                const float was = Field<float>(inv, InvManager_CurrentFuel);
                Field<float>(inv, InvManager_CurrentFuel) = static_cast<float>(r.a) / 100.0f;
                Log("GalaxyHelm: our fuel set to the host's: " + std::to_string(static_cast<int>(was)) + " -> " + std::to_string(r.a / 100));
            }
            return;
        }
        static const char* codes[4] = { "ok", "declined", "busy", "failed" };
        const unsigned c = static_cast<unsigned>(r.result);
        Log("GalaxyHelm: the host's answer to our galaxy action " + std::to_string(static_cast<int>(r.op)) + " #" + std::to_string(r.requestId) +
            ": " + (c < 4 ? codes[c] : "?") + " (" + std::to_string(r.a) + ")");
        if (r.result == GalaxyActionCode::Failed) GameState::Get().SetStatus("The host couldn't record that find in its game.");
        // v0.21.2: a story find the host was asked about (r.a 3): its answer
        if (r.op == GalaxyActionOp::Survey && r.a == 3) {
            if (r.result == GalaxyActionCode::Ok) GameState::Get().SetStatus("The host accepted: your find changed the story for everyone.");
            else if (r.result == GalaxyActionCode::Declined) GameState::Get().SetStatus("The host declined your find: the story doesn't change.");
            else if (r.result == GalaxyActionCode::Busy) GameState::Get().SetStatus("The host couldn't be asked about your find now (another request was open).");
        }
    });
    NetManager::Get().RegisterHandler(PacketType::Helm, [this](uint8_t slot, const uint8_t* d, size_t) {
        HelmPacket p; memcpy(&p, d, sizeof(p));
        NetManager& net = NetManager::Get();
        if (net.IsHost()) {
            if (slot == 0) return;
            if (p.op == HelmOp::Request) {
                const bool hostAtMap = InGalaxyMode();
                if (m_pilot == 0xFF && !hostAtMap) { HostSetPilot(slot, "asked for it"); return; }
                HelmPacket r{};
                r.op = HelmOp::State;
                r.pilotSlot = m_pilot == 0xFF ? 0 : m_pilot;   // the host itself is at its map
                r.flags = kHelmRefused;
                net.SendToSlot(slot, CH_WORLD, r, true);
                Log("GalaxyHelm: " + net.SlotName(slot) + " asked for the galaxy map; refused, " +
                    (m_pilot == 0xFF ? std::string("the host is at its own map") : net.SlotName(m_pilot) + " holds it"));
            } else if (p.op == HelmOp::Release && slot == m_pilot) {
                HostSetPilot(0xFF, (net.SlotName(slot) + " left its map").c_str());
            }
            return;
        }
        if (p.op != HelmOp::State) return;
        const uint8_t me = net.MySlot();
        const bool refused = (p.flags & kHelmRefused) != 0;
        if (!refused) m_pilot = p.pilotSlot;
        if (refused && m_asked) {
            m_asked = false;
            const std::string who = p.pilotSlot == 0 ? std::string("The host") : net.SlotName(p.pilotSlot);
            GameState::Get().SetStatus(who + " is at the galaxy map.");
            Log("GalaxyHelm: the host refused our galaxy map request: " + who + " is at the galaxy map");
            return;
        }
        if (!refused && p.pilotSlot == me && !m_wePilot) {
            m_asked = false;
            m_wePilot = true;
            m_grantedMs = EngineBridge::NowMs();
            m_mapSeen = false;
            m_inputLogs = 0;
            m_orbitPlanet = nullptr;   // v0.21.7
            m_landMissLogged = false;
            { UObject* inv = Inventory(); m_creditsAtGrant = inv ? Field<int32_t>(inv, InvManager_Credits) : -1; }   // v0.18.128
            KismetSync::Get().SetHelmLocal(true);
            WorldSync::Get().SetKeepGalaxyLevels(true);
            const bool fired = KismetSync::Get().FireGalaxyUse(m_useHash, m_useOriginator);
            GameState::Get().SetStatus("The galaxy map is yours.");
            Log(std::string("GalaxyHelm: the host gave us the galaxy map; our own use ") + (fired ? "fired here" : "did NOT fire (use the console again)"));
        } else if (!refused && p.pilotSlot != me && m_wePilot) {
            // the host took it back (we left, timed out or disconnected on its side)
            m_wePilot = false;
            RestoreStoryFinds();
            RestoreLanding();
            KismetSync::Get().SetHelmLocal(false);
            WorldSync::Get().SetKeepGalaxyLevels(false);
            Log("GalaxyHelm: the galaxy map is no longer ours (the host's state: pilot " + std::to_string(p.pilotSlot) + ")");
        } else if (!refused && p.pilotSlot != 0xFF && p.pilotSlot != me) {
            Log("GalaxyHelm: " + (p.pilotSlot == 0 ? std::string("the host") : net.SlotName(p.pilotSlot)) + " is at the galaxy map");
        }
    });
}

bool GalaxyHelm::ClientRequest(uint32_t useHash, const std::string& originatorPath) {
    NetManager& net = NetManager::Get();
    if (!net.IsClient()) return false;
    const double now = EngineBridge::NowMs();
    if (m_wePilot) {      // ours already (a second press while the map opens): fire again
        KismetSync::Get().FireGalaxyUse(useHash, originatorPath);
        return true;
    }
    if (m_asked && now - m_askedMs < kAskWaitMs) { GameState::Get().SetStatus("Still waiting for the host..."); return false; }
    m_asked = true;
    m_askedMs = now;
    m_useHash = useHash;
    m_useOriginator = originatorPath;
    HelmPacket r{};
    r.op = HelmOp::Request;
    net.SendToHost(CH_WORLD, r, true);
    GameState::Get().SetStatus("Asking the host for the galaxy map...");
    Log("GalaxyHelm: asked the host for the galaxy map");
    return true;
}

void GalaxyHelm::Tick() {
    NetManager& net = NetManager::Get();
    if (!net.IsHandshaken() && !net.IsHost()) return;
    const double now = EngineBridge::NowMs();
    if (net.IsHost()) HostTick(now);
    else ClientTick(now);
}

void GalaxyHelm::ClientTick(double now) {
    if (m_asked && now - m_askedMs > kAskWaitMs) { m_asked = false; Log("GalaxyHelm: no answer from the host about the galaxy map"); }
    if (m_landAnswerWait && now - m_landAnswerMs > 45000.0) { m_landAnswerWait = false; Log("GalaxyHelm: no answer from the host about our landing"); }
    if (!m_wePilot) { m_closeForLand = false; return; }
    // v0.21.14 (G1): the host accepted our landing; a map that is still open is closed again (every 3 s, three times)
    if (m_closeForLand && InGalaxyMode() && now - m_closeForLandMs > 3000.0 * m_closeTries) {
        if (m_closeTries < 3) { ++m_closeTries; CloseOwnMap("our map is still open for the host's landing", m_closeTries >= 3 ? 2 : 1); }
        else if (m_closeTries == 3) {
            ++m_closeTries;
            GameState::Get().SetStatus("Close your galaxy map: the host is landing on " + m_landWhere + ".");
            Log("GalaxyHelm: our map didn't close for the host's landing; asked the player to close it");
        }
    }
    // v0.21.2 (rule 8): the Reapers caught us (OnReaperCaught swallowed the game over): the chase ends and our map closes, a frame
    // after the timer's own call
    if (m_caughtSystem) {
        UObject* sys = m_caughtSystem;
        m_caughtSystem = nullptr;
        EngineBridge& eb = EngineBridge::Get();
        if (eb.IsLiveObject(sys) && eb.IsA(sys, "SFXSystem")) {
            Parms::NoParms np{};
            const bool ended = eb.Call(sys, "ReaperChaseEnd", "SFXSystem", &np);   // grace timer, chase music, its Kismet event
            Field<uint32_t>(sys, System_Flags150) &= ~System_bReapersChasePlayer;
            Log(std::string("GalaxyHelm: the chase in ") + GalaxyView::Get().ObjName(sys) + (ended ? " ended here" : ": ReaperChaseEnd FAILED"));
        }
        CloseOwnMap("the Reapers caught the ship");
    }
    if (InGalaxyMode()) { m_mapSeen = true; m_lastMapMs = now; ClientWatchFinds(now); HoldLanding(now); return; }   // v0.18.127: step 3
    const bool closed = m_mapSeen ? now - m_lastMapMs > kClosedForMs : now - m_grantedMs > kNeverOpenedMs;
    if (!closed) return;
    m_wePilot = false;
    RestoreStoryFinds();
    RestoreLanding();
    KismetSync::Get().SetHelmLocal(false);
    WorldSync::Get().SetKeepGalaxyLevels(false);
    if (m_mapSeen) {   // v0.18.128 (step 4): where we left the ship, its fuel, and the credits our fuel purchases took
        GalaxyActionPacket t{};
        t.op = GalaxyActionOp::Travel;
        t.requestId = ++m_requestId;
        t.a = PlotInt(kPlotMapLevel);
        UObject* inv = Inventory();
        t.b = inv ? static_cast<int32_t>(Field<float>(inv, InvManager_CurrentFuel) * 100.0f) : -1;
        const int32_t credits = inv ? Field<int32_t>(inv, InvManager_Credits) : m_creditsAtGrant;
        t.c = m_creditsAtGrant >= 0 && credits < m_creditsAtGrant ? m_creditsAtGrant - credits : 0;
        char pos[96];
        snprintf(pos, sizeof(pos), "%.3f %.3f %d %d %d", PlotFloat(kPlotShipX), PlotFloat(kPlotShipY),
                 PlotInt(kPlotPlace[0]), PlotInt(kPlotPlace[1]), PlotInt(kPlotPlace[2]));
        CopyToField(t.path, pos);
        NetManager::Get().SendToHost(CH_WORLD, t, true);
        Log("GalaxyHelm: told the host where we left the ship (level " + std::to_string(t.a) + ", at " + pos + "), fuel " +
            std::to_string(t.b / 100) + ", credits spent " + std::to_string(t.c));
    }
    HelmPacket r{};
    r.op = HelmOp::Release;
    NetManager::Get().SendToHost(CH_WORLD, r, true);
    Log(std::string("GalaxyHelm: gave the galaxy map back (") + (m_mapSeen ? "our map closed" : "our map never opened") + ")");
}

void GalaxyHelm::HostTick(double now) {
    NetManager& net = NetManager::Get();
    if (m_pilot != 0xFF && m_pilot != 0 && !net.IsSlotReady(m_pilot)) { HostSetPilot(0xFF, "the pilot left the session"); return; }
    HostLandTick(now);                                // v0.21.14 (G1)
    HostLandWatch(now);                               // v0.21.45
    const bool clientPilots = m_pilot != 0xFF && m_pilot != 0;
    if (clientPilots != m_hostGated) {
        KismetSync::Get().GateHostGalaxyUses(clientPilots);
        m_hostGated = clientPilots;
    }
    // the host waits (the user, 11 Nov ~20:05): a host map opened anyway while a client flies is closed
    if (clientPilots && InGalaxyMode() && now - m_hostCloseMs > 2000.0) {
        m_hostCloseMs = now;
        CloseOwnMap("our own galaxy map opened while a client holds it");
        GameState::Get().SetStatus(net.SlotName(m_pilot) + " is at the galaxy map.");
    }
    // v0.21.3: a mission resets the game's Reaper alerts (ResetGlobalReaperAlertLevels); kept alerts end there, kept scans stay
    if (EngineBridge::Get().InMission() && std::any_of(m_kept.begin(), m_kept.end(), [](const Kept& k) { return !k.planet; })) {
        m_kept.erase(std::remove_if(m_kept.begin(), m_kept.end(), [](const Kept& k) { return !k.planet; }), m_kept.end());
        Log("GalaxyHelm: a mission: the Reaper alerts kept from co-op players' helms are the game's again");
    }
    HostFindKismetTick(now);                          // v0.21.58 (002221)
    if (clientPilots) return;
    if (InGalaxyMode()) {
        if (!m_hostMapOpen) { m_hostMapOpen = true; m_keptNextMs = now + 2000.0; for (Kept& k : m_kept) k.logs = 0; }
        m_hostMapLastMs = now;
        if (!m_kept.empty() && now >= m_keptNextMs) { m_keptNextMs = now + 2000.0; HostReapplyKept(); }
    } else if (m_hostMapOpen && now - m_hostMapLastMs > kClosedForMs) m_hostMapOpen = false;
}

// v0.21.58 (me3-qa 002221, n18: after the host's F7 on a client's Leviathan find GAWAsset_Exp1_Lev002_3B the host's screen stayed
// black, StuckWatch orphan-fade): FeatureProbed raises the find's GAWProbedEvent, and BioD_Nor_203CIC's
// GalaxyMap.Exp_Pack1_Scan_Events runs on the host too: its transition picks EDI's message, BlackScreen_2 turns black on,
// CloseGalaxyMap_0 opens SeqAct_Gate_0 ("Wait for galaxy map to close"), and only the sequence's "Map Closed" input passes the gate
// to ShowMessage_0, whose A button fades from black (BlackScreen_1) and opens the galaxy map again. With our map closed (a client
// flew) that input never comes. The story part (the transition, the plot) has run by then; the gates that chain opened are closed
// again (a later map close of ours would show the stale message and reopen the map) and the black screen is lifted.
void GalaxyHelm::HostFindKismetSnapshot() {
    m_findGates.clear();
    EngineBridge& eb = EngineBridge::Get();
    TArray<UObject*>* objs = eb.GObjects();
    UClass* gate = eb.FindClass("SeqAct_Gate");
    if (!objs || !objs->Data || !gate) return;
    for (int i = 0; i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || Field<UClass*>(o, Object_Class) != gate) continue;
        if (Field<uint32_t>(o, SeqActGate_Flags100) & SeqActGate_bOpen) continue;
        std::string path = eb.FullPath(o, 8);
        std::transform(path.begin(), path.end(), path.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (path.find(".galaxymap.") == std::string::npos) continue;
        m_findGates.emplace_back(o, i);
    }
}

void GalaxyHelm::HostFindKismetTick(double now) {
    if (m_findFixUntilMs <= 0) return;
    EngineBridge& eb = EngineBridge::Get();
    TArray<UObject*>* objs = eb.GObjects();
    const bool ending = now >= m_findFixUntilMs || InGalaxyMode();
    // the gates are closed at the end of the window: the chain's gate opens 0.05 s after its black screen
    if (ending) {
        std::string names;
        if (!InGalaxyMode() && objs && objs->Data)
            for (auto& g : m_findGates) {
                if (g.second < 0 || g.second >= objs->Count || objs->Data[g.second] != g.first) continue;
                uint32_t& f = Field<uint32_t>(g.first, SeqActGate_Flags100);
                if (!(f & SeqActGate_bOpen)) continue;
                f &= ~SeqActGate_bOpen;
                ++m_findGatesClosed;
                if (m_findGatesClosed <= 4) names += (names.empty() ? "" : ", ") + eb.FullPath(g.first, 3);
            }
        if (m_findGatesClosed)
            Log("GalaxyHelm: " + m_findFixWhat + "'s galaxy-map Kismet opened " + std::to_string(m_findGatesClosed) +
                " gate(s) that wait for our map to close (it never opened): closed again: " + names);
        m_findGates.clear();
        m_findFixUntilMs = 0;
        return;
    }
    if (m_findBlackLogged) return;
    bool lifted = false;
    if (WorldSync::Get().LiftBlackScreen(&lifted)) {
        m_findBlackLogged = true;
        Log("GalaxyHelm: " + m_findFixWhat + "'s galaxy-map Kismet put our black screen up while our map is closed (its message waits for a map "
            "close that never comes): " + (lifted ? "lifted" : "Hide FAILED"));
        COOP_EXPECT_MSG(lifted, "V2158-1", "the black screen after an accepted story find couldn't be lifted");
    }
}

void GalaxyHelm::HostSetPilot(uint8_t slot, const char* why) {
    NetManager& net = NetManager::Get();
    m_pilot = slot;
    m_pilotSinceMs = EngineBridge::NowMs();
    HelmPacket s{};
    s.op = HelmOp::State;
    s.pilotSlot = slot;
    net.Broadcast(CH_WORLD, s, true);
    if (slot == 0xFF) Log(std::string("GalaxyHelm: nobody holds the galaxy map now (") + why + ")");
    else {
        Log("GalaxyHelm: " + net.SlotName(slot) + " holds the galaxy map (" + why + "); our own galaxy map uses wait");
        if (UObject* inv = Inventory()) {   // v0.18.128 (step 4): one ship, our fuel
            GalaxyActionResultPacket f{};
            f.op = GalaxyActionOp::Travel;
            f.requestId = 0;
            f.a = static_cast<int32_t>(Field<float>(inv, InvManager_CurrentFuel) * 100.0f);
            net.SendToSlot(slot, CH_WORLD, f, true);
        }
        GameState::Get().SetStatus(net.SlotName(slot) + " is at the galaxy map.");
    }
}

// SFXGame.txt BioSFHandler_GalaxyMap.CloseUI (the map's own close), on the screen SFXGameModeGalaxy.GetGalaxyMap gives
bool GalaxyHelm::CloseOwnMap(const char* why, int exitMode) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    UObject* mgr = pc && eb.IsA(pc, "BioPlayerController") ? Field<UObject*>(pc, BioPC_GameModeManager2) : nullptr;
    UObject* m = nullptr;
    if (mgr && eb.IsLiveObject(mgr)) {
        auto& modes = Field<TArray<UObject*>>(mgr, GameModeManager_GameModes);
        m = modes.Data && modes.Count > 11 ? modes.Data[11] : nullptr;
    }
    bool ok = false;
    if (m && eb.IsLiveObject(m) && eb.IsA(m, "SFXGameModeGalaxy")) {
        Parms::ObjectReturn r{ nullptr };
        UObject* gui = eb.Call(m, "GetGalaxyMap", "SFXGameModeGalaxy", &r) ? static_cast<UObject*>(r.ReturnValue) : nullptr;
        const bool live = gui && eb.IsLiveObject(gui) && eb.IsA(gui, "BioSFHandler_GalaxyMap");
        if (live && exitMode == 0) {
            Parms::NoParms np{};
            ok = eb.Call(gui, "CloseUI", "BioSFHandler_GalaxyMap", &np);
        } else if (live) {
            // v0.21.15 (001533: in orbit CloseUI only hid the planet panel and the map stayed open): ExitGalaxyMap closes from any
            // camera state (2 = forced: past its zoom/message-box/can-exit checks)
            Parms::ExitGalaxyMap x{};
            x.bForcedExit = exitMode == 2 ? 1u : 0u;
            ok = eb.Call(gui, "ExitGalaxyMap", "BioSFHandler_GalaxyMap", &x);
        }
    }
    const char* how = exitMode == 0 ? "CloseUI" : exitMode == 1 ? "ExitGalaxyMap" : "ExitGalaxyMap, forced";
    Log(std::string("GalaxyHelm: ") + why + ": " + (ok ? std::string("our galaxy map asked to close (") + how + ")" : std::string("could NOT close our galaxy map")) +
        " (camera state " + std::to_string(GalaxyView::Get().Camera() ? Field<int32_t>(GalaxyView::Get().Camera(), GalaxyCam_CurrentState) : -1) + ")");
    return ok;
}

// v0.21.2 (docs/LE3/DESIGN_galaxy_map_2026-11-12.md rule 8, R1; the user, 11 Nov ~18:45: "a client's Reaper chase closes its map
// with no game over, and the alert is kept"). SFXGame.txt #47144 SFXSystem.ReaperCaughtPlayer is the chase's game-over path: the
// timer BeginReaperGracePeriod sets on the PlayerController (SetTimer(m_fReaperGraceTime, FALSE, 'ReaperCaughtPlayer', Self)) calls
// it through ProcessEvent; it blacks the screen and sets the ReaperGameOver timer (SpawnGameOverGUI). On a client pilot it doesn't
// run: the next tick ends the chase (ReaperChaseEnd with m_bReapersChasePlayer still set: the timer, the music, its Kismet event)
// and closes the map, and the host is told (op Other, a = 1, b = the alert x100, path = the system) to keep the alert there.
bool GalaxyHelm::OnReaperCaught(UObject* system) {
    if (!NetManager::Get().IsClient() || !m_wePilot) return true;
    EngineBridge& eb = EngineBridge::Get();
    if (!system || !eb.IsLiveObject(system) || !eb.IsA(system, "SFXSystem")) return true;
    if (m_caughtSystem) return false;                                // already on its way
    m_caughtSystem = system;
    const float level = Field<float>(system, System_ReaperAlertLevel);
    GalaxyActionPacket a{};
    a.op = GalaxyActionOp::Other;
    a.requestId = ++m_requestId;
    a.a = 1;
    a.b = static_cast<int32_t>(level * 100.0f);
    const std::string path = eb.FullPath(system, 12);
    CopyToField(a.path, path);
    a.pathHash = HashLowerPath(path);
    NetManager::Get().SendToHost(CH_WORLD, a, true);
    m_alertSystem = system;
    m_alertSent = level;
    GameState::Get().SetStatus("The Reapers caught the ship: your galaxy map closes (no game over in co-op). The alert stays.");
    Log("GalaxyHelm: the Reapers caught our ship in " + GalaxyView::Get().ObjName(system) + " (alert " + std::to_string(static_cast<int>(level)) +
        "): no game over here; our map closes and the host keeps the alert");
    return false;
}

// v0.18.127 (docs/LE3/DESIGN_galaxy_map_2026-11-12.md step 3; QA 001181-001189): a client pilot's war-asset finds and system scans
// committed through the host. A war-asset find is SFXGameContent.SFXPlanetFeatureGAWAsset.FeatureProbed ->
// SFXGAWAssetsHandler.UnlockGAWAsset(AssetID) or UnlockGAWAssetByAssetName(AssetName) (BioD_Nor_203aGalaxyMap.txt #121); a system
// scan reaching a planet is BioPlanet.OnSystemScan (SFXGame.txt #13279). Both are script-to-script on the pilot's side, so the
// pilot polls: each GAW feature's IsGAWAssetUnlocked and each planet's HasBeenSystemScanned in its current system, against a
// snapshot taken when it enters that system. Story features (their own transitions) are left to the host (landings ask it).
namespace {

uint32_t HashLower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return Fnv1a32(s.c_str());
}

void ForEachPlanet(UObject* sys, const std::function<void(UObject*)>& fn) {
    EngineBridge& eb = EngineBridge::Get();
    if (!sys || !eb.IsLiveObject(sys) || !eb.IsA(sys, "SFXSystem")) return;
    auto& kids = Field<TArray<UObject*>>(sys, GalaxyObject_Children);
    for (int32_t i = 0; kids.Data && i < kids.Count && i < 64; ++i)
        if (kids.Data[i] && eb.IsLiveObject(kids.Data[i]) && eb.IsA(kids.Data[i], "BioPlanet")) fn(kids.Data[i]);
}

void ForEachAsset(UObject* planet, const std::function<void(UObject*)>& fn) {
    EngineBridge& eb = EngineBridge::Get();
    std::vector<UObject*> seen;
    for (size_t arr : { GalaxyObject_Children, Planet_Features, Planet_AutoGrantedFeatures }) {
        auto& list = Field<TArray<UObject*>>(planet, arr);
        for (int32_t i = 0; list.Data && i < list.Count && i < 40; ++i) {
            UObject* f = list.Data[i];
            if (!f || !eb.IsLiveObject(f) || !eb.IsA(f, "SFXPlanetFeatureGAWAsset")) continue;
            if (std::find(seen.begin(), seen.end(), f) != seen.end()) continue;
            seen.push_back(f);
            fn(f);
        }
    }
}

bool CallBool(UObject* o, const char* fn, const char* cls) {
    Parms::BoolReturn r{ 0 };
    return EngineBridge::Get().Call(o, fn, cls, &r) && r.ReturnValue != 0;
}
bool AssetUnlocked(UObject* f) { return CallBool(f, "IsGAWAssetUnlocked", "SFXPlanetFeatureGAWAsset"); }
bool PlanetScanned(UObject* p) { return CallBool(p, "HasBeenSystemScanned", "BioPlanet"); }

int32_t AssetIdOf(UObject* f) {
    EngineBridge& eb = EngineBridge::Get();
    const int32_t off = eb.PropertyOffset(eb.ClassOf(f), "AssetID");
    return off > 0 ? Field<int32_t>(f, static_cast<size_t>(off)) : -1;
}
std::string AssetNameOf(UObject* f) {
    EngineBridge& eb = EngineBridge::Get();
    const int32_t off = eb.PropertyOffset(eb.ClassOf(f), "AssetName");
    return off > 0 ? EngineBridge::FStringToUtf8(Field<FStringRaw>(f, static_cast<size_t>(off))) : std::string();
}

// the live SFXGAWAssetsHandler (SFXLocalPlayer's; GetGAWHandler is static), for a find whose feature isn't loaded on the host
UObject* GawHandler() {
    EngineBridge& eb = EngineBridge::Get();
    TArray<UObject*>* objs = eb.GObjects();
    UClass* cls = eb.FindClass("SFXGAWAssetsHandler");
    for (int32_t i = 0; cls && objs && objs->Data && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (o && eb.IsA(o, cls) && !eb.IsPendingKill(o) && strncmp(eb.Name(o), "Default__", 9) != 0) return o;
    }
    return nullptr;
}

}   // namespace


void GalaxyHelm::ClientWatchFinds(double now) {
    if (now < m_findsNextMs) return;
    m_findsNextMs = now + 500.0;
    EngineBridge& eb = EngineBridge::Get();
    UObject* cam = GalaxyView::Get().Camera();
    UObject* sys = cam ? Field<UObject*>(cam, GalaxyCam_CurrentSystem) : nullptr;
    if (!sys || !eb.IsLiveObject(sys) || !eb.IsA(sys, "SFXSystem")) { m_findsSystem = nullptr; return; }
    const bool fresh = sys != m_findsSystem;
    if (fresh) {
        m_findsSystem = sys; m_scanned.clear(); m_unlocked.clear();
        RestoreStoryFinds();                     // v0.21.2: the last system's held finds get their transitions back
        HoldStoryFinds(sys);
    }
    ClientWatchAlert(sys, now);                  // v0.21.2 (rule 8)
    NetManager& net = NetManager::Get();
    ForEachPlanet(sys, [&](UObject* planet) {
        const bool s = PlanetScanned(planet);
        auto it = m_scanned.find(planet);
        if (!fresh && it != m_scanned.end() && !it->second && s) {
            GalaxyActionPacket a{};
            a.op = GalaxyActionOp::Resource;
            a.requestId = ++m_requestId;
            const std::string path = eb.FullPath(planet, 12);
            CopyToField(a.path, path);
            a.pathHash = HashLower(path);
            net.SendToHost(CH_WORLD, a, true);
            Log("GalaxyHelm: our scan reached " + GalaxyView::Get().ObjName(planet) + "; asked the host to record it (" + path + ")");
        }
        m_scanned[planet] = s;
        ForEachAsset(planet, [&](UObject* f) {
            const bool u = AssetUnlocked(f);
            auto ft = m_unlocked.find(f);
            if (!fresh && ft != m_unlocked.end() && !ft->second && u) {
                GalaxyActionPacket a{};
                a.op = GalaxyActionOp::Survey;
                a.requestId = ++m_requestId;
                a.a = AssetIdOf(f);
                const std::string name = AssetNameOf(f);
                const std::string path = eb.FullPath(f, 12) + "|" + name;
                CopyToField(a.path, path);
                a.pathHash = HashLower(eb.FullPath(f, 12));
                auto held = m_heldTransitions.find(f);   // v0.21.2: b = its own transition (a story find: the host is asked), -1 none
                a.b = held != m_heldTransitions.end() ? held->second : -1;
                net.SendToHost(CH_WORLD, a, true);
                Log("GalaxyHelm: we found war asset " + (name.empty() ? std::to_string(a.a) : name) + " on " + GalaxyView::Get().ObjName(planet) +
                    (a.b >= 0 ? "; it changes the story (transition " + std::to_string(a.b) + ", held here): asked the host" : "; asked the host to record it"));
                if (a.b >= 0) GameState::Get().SetStatus("Your find changes the story: asking the host...");
            }
            m_unlocked[f] = u;
        });
    });
    if (fresh) Log("GalaxyHelm: watching " + GalaxyView::Get().ObjName(sys) + " for finds (" + std::to_string(m_scanned.size()) + " planets, " +
                   std::to_string(m_unlocked.size()) + " war assets)");
}

// v0.21.2 (the user's 11 Nov rule, DECISIONS 2683d765: what starts a mission or cutscene asks the host; QA 001129-001141: a story
// find runs its feature's plot transition): the war-asset features that run a transition when found (SFXPlanetFeatureGAWAsset and
// its DLC subclass SFXPlanetFeatureGAWUpdate, BioD_Nor_203aGalaxyMap.txt #121/#152: FeatureProbed unlocks the asset, then
// SFXPlanetFeature.FeatureProbed -> PerformTransition, which does nothing for FeatureTransition -1, SFXGame.txt #13159). Ours are
// held at -1 while we fly this system: our find unlocks the asset here only, and the host runs the whole find on its F7.
void GalaxyHelm::HoldStoryFinds(UObject* system) {
    int n = 0;
    std::string names;
    ForEachPlanet(system, [&](UObject* planet) {
        ForEachAsset(planet, [&](UObject* f) {
            int32_t& t = Field<int32_t>(f, PlanetFeature_FeatureTransition);
            if (t < 0 || AssetUnlocked(f) || m_heldTransitions.count(f)) return;
            m_heldTransitions[f] = t;
            t = -1;
            if (++n <= 4) names += (names.empty() ? "" : ", ") + EngineBridge::Get().NameWithNumber(f) + " (" + std::to_string(m_heldTransitions[f]) + ")";
        });
    });
    if (n) Log("GalaxyHelm: " + std::to_string(n) + " story finds in " + GalaxyView::Get().ObjName(system) + " held here (the host runs them): " + names);
}

void GalaxyHelm::RestoreStoryFinds() {
    EngineBridge& eb = EngineBridge::Get();
    int n = 0;
    for (auto& h : m_heldTransitions)
        if (h.first && eb.IsLiveObject(h.first) && eb.IsA(h.first, "SFXPlanetFeature")) { Field<int32_t>(h.first, PlanetFeature_FeatureTransition) = h.second; ++n; }
    if (n) Log("GalaxyHelm: " + std::to_string(n) + " held story finds have their transitions back");
    m_heldTransitions.clear();
}

// v0.21.2 (rule 8, "an Other op keeps the alert on the host"): SFXSystem.m_fReaperAlertLevel rises with the pilot's scans
// (AddReaperAlertValue); a change of 5 or more, or reaching 100 (the chase), goes to the host as op Other, a = 0, b = the level x100
void GalaxyHelm::ClientWatchAlert(UObject* system, double now) {
    const float level = Field<float>(system, System_ReaperAlertLevel);
    if (system != m_alertSystem) { m_alertSystem = system; m_alertSent = level; return; }   // the level it had when we came in
    const bool crossed = level >= 100.0f && m_alertSent < 100.0f;
    if ((!crossed && std::fabs(level - m_alertSent) < 5.0f) || now < m_alertNextMs) return;
    m_alertNextMs = now + 1000.0;
    m_alertSent = level;
    EngineBridge& eb = EngineBridge::Get();
    GalaxyActionPacket a{};
    a.op = GalaxyActionOp::Other;
    a.requestId = ++m_requestId;
    a.a = 0;
    a.b = static_cast<int32_t>(level * 100.0f);
    const std::string path = eb.FullPath(system, 12);
    CopyToField(a.path, path);
    a.pathHash = HashLower(path);
    NetManager::Get().SendToHost(CH_WORLD, a, true);
    Log("GalaxyHelm: the Reaper alert in " + GalaxyView::Get().ObjName(system) + " is " + std::to_string(static_cast<int>(level)) +
        (crossed ? " (the Reapers chase us)" : "") + "; told the host");
}

// host: a pilot's story find (Survey, b = its transition): our F7/F8 prompt; on F7 the find runs here, transition and all
void GalaxyHelm::HostStoryFind(uint8_t slot, const GalaxyActionPacket& p) {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    const std::string full = SafeString(p.path);
    const size_t bar = full.find('|');
    const std::string fpath = full.substr(0, bar);
    const std::string name = bar == std::string::npos ? std::string() : full.substr(bar + 1);
    UObject* f = eb.FindObjectByPath(fpath, "SFXPlanetFeatureGAWAsset");
    UObject* planet = f && eb.IsLiveObject(f) ? Field<UObject*>(f, Object_Outer) : nullptr;
    const std::string where = planet && eb.IsLiveObject(planet) ? GalaxyView::Get().ObjName(planet) : std::string("a planet");
    const std::string what = "record the find " + (name.empty() ? std::string("of a war asset") : name) + " on " + where;
    GalaxyActionResultPacket r{};
    r.op = p.op;
    r.requestId = p.requestId;
    r.a = 3;                                       // the client's "story find answered" mark
    const uint8_t requestId = p.requestId;
    const int32_t transition = p.b;
    const bool asked = KismetSync::Get().AskHostPrompt(slot, what, [slot, requestId, fpath, name, transition](bool yes) {
        EngineBridge& eb2 = EngineBridge::Get();
        NetManager& net2 = NetManager::Get();
        GalaxyActionResultPacket res{};
        res.op = GalaxyActionOp::Survey;
        res.requestId = requestId;
        res.a = 3;
        const std::string who = net2.SlotName(slot);
        if (!yes) {
            res.result = GalaxyActionCode::Declined;
            Log("GalaxyHelm: we declined " + who + "'s story find " + fpath);
        } else {
            UObject* feat = eb2.FindObjectByPath(fpath, "SFXPlanetFeatureGAWAsset");
            bool ok = false;
            std::string how;
            if (feat && eb2.IsLiveObject(feat)) {
                const int32_t own = Field<int32_t>(feat, PlanetFeature_FeatureTransition);
                if (AssetUnlocked(feat)) how = "already found here (its transition " + std::to_string(own) + " not run again)";
                else {
                    GalaxyHelm& gh = GalaxyHelm::Get();
                    const bool mapClosed = !InGalaxyMode();
                    if (mapClosed) gh.HostFindKismetSnapshot();   // v0.21.58 (002221)
                    Parms::NoParms np{};
                    eb2.Call(feat, "FeatureProbed", "SFXPlanetFeatureGAWAsset", &np);   // the unlock, then its transition
                    if (mapClosed) {
                        gh.m_findFixUntilMs = EngineBridge::NowMs() + 8000.0;
                        gh.m_findFixWhat = name.empty() ? std::string("the find") : name;
                        gh.m_findBlackLogged = false;
                        gh.m_findGatesClosed = 0;
                    }
                    ok = AssetUnlocked(feat);
                    how = std::string("our own feature's FeatureProbed (transition ") + std::to_string(own) + "): " + (ok ? "found" : "still locked");
                    if (ok) how += SaveSystemOf(feat) ? "; the system's record saved" : "; the system's record NOT saved";
                }
            } else how = "the feature isn't loaded here";
            res.result = ok ? GalaxyActionCode::Ok : GalaxyActionCode::Failed;
            Log("GalaxyHelm: we accepted " + who + "'s story find " + fpath + " (the client's transition " + std::to_string(transition) + "): " + how);
            if (ok) {
                const std::string line = who + " found " + (name.empty() ? std::string("a war asset") : name) + " (it changes the story)";
                GameState::Get().SetStatus(line);
                CoopHud::Get().SendChat(line, true);
            }
        }
        if (net2.IsSlotReady(slot)) net2.SendToSlot(slot, CH_WORLD, res, true);
    });
    if (!asked) {
        r.result = GalaxyActionCode::Busy;
        net.SendToSlot(slot, CH_WORLD, r, true);
    }
    Log("GalaxyHelm: " + net.SlotName(slot) + " found " + (name.empty() ? std::to_string(p.a) : name) + " on " + where + ", a story find (transition " +
        std::to_string(p.b) + "): " + (asked ? "asking us (F7/F8)" : "we are busy; told them"));
}

void GalaxyHelm::HostAction(uint8_t slot, const GalaxyActionPacket& p) {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    GalaxyActionResultPacket r{};
    r.op = p.op;
    r.requestId = p.requestId;
    r.result = GalaxyActionCode::Declined;
    const std::string who = net.SlotName(slot);
    const std::string full = SafeString(p.path);
    if (slot != m_pilot) {
        r.result = GalaxyActionCode::Busy;
        Log("GalaxyHelm: " + who + "'s galaxy action without the helm: refused");
    } else if (p.op == GalaxyActionOp::Survey && p.b >= 0) {
        HostStoryFind(slot, p);                     // v0.21.2: answered after the host's F7/F8
        return;
    } else if (p.op == GalaxyActionOp::Other) {
        // v0.21.2 (rule 8): the pilot's Reaper alert (a = 0) or its chase caught the ship (a = 1); the alert is kept here
        UObject* sys = eb.FindObjectByPath(full, "SFXSystem");
        const float level = static_cast<float>(p.b) / 100.0f;
        bool ok = false;
        if (sys && eb.IsLiveObject(sys)) {
            Parms::SetReaperAlertLevel s{};
            s.fLevel = level;
            ok = eb.Call(sys, "SetReaperAlertLevel", "SFXSystem", &s);   // the level and the system's save record (SetSaveData)
        }
        r.result = ok ? GalaxyActionCode::Ok : GalaxyActionCode::Failed;
        const std::string where = sys && eb.IsLiveObject(sys) ? GalaxyView::Get().ObjName(sys) : full;
        HostKeep(full, who, false, level);   // v0.21.3: set again on our own map if it loses it
        Log("GalaxyHelm: " + who + "'s Reaper alert in " + where + ": " + std::to_string(static_cast<int>(level)) + (p.a == 1 ? " (caught by the Reapers)" : "") +
            (ok ? "; kept here" : "; NOT set here (the system isn't loaded); kept for our map"));
        if (p.a == 1) {
            const std::string line = "The Reapers caught " + who + "'s ship in " + where + ": its map closed (no game over in co-op)";
            GameState::Get().SetStatus(line);
            CoopHud::Get().SendChat(line, true);
        }
    } else if (p.op == GalaxyActionOp::Survey) {
        const size_t bar = full.find('|');
        const std::string fpath = full.substr(0, bar);
        const std::string name = bar == std::string::npos ? std::string() : full.substr(bar + 1);
        const std::string what = name.empty() ? "war asset " + std::to_string(p.a) : name;
        UObject* f = eb.FindObjectByPath(fpath, "SFXPlanetFeatureGAWAsset");
        std::string how;
        bool ok = false;
        if (f && eb.IsLiveObject(f)) {
            if (AssetUnlocked(f)) { ok = true; r.a = 2; how = "already ours"; }
            else {
                Parms::NoParms np{};
                eb.Call(f, "FeatureProbed", "SFXPlanetFeatureGAWAsset", &np);
                ok = AssetUnlocked(f);
                r.a = ok ? 1 : 0;
                how = std::string("our own feature's FeatureProbed: ") + (ok ? "unlocked" : "still locked");
            }
        } else if (UObject* h = GawHandler()) {
            // the feature isn't loaded here (our galaxy map is closed): the handler itself, as the feature would call it
            if (p.a > -1) {
                Parms::GAWUnlockById u{};
                u.Id = p.a;
                ok = eb.Call(h, "UnlockGAWAsset", "SFXGAWAssetsHandler", &u) && u.ReturnValue;
                how = std::string("UnlockGAWAsset(") + std::to_string(p.a) + ")";
            } else if (!name.empty()) {
                std::wstring w(name.begin(), name.end());
                Parms::GAWUnlockByName u{};
                u.AssetName = { w.data(), static_cast<int32_t>(w.size() + 1), static_cast<int32_t>(w.size() + 1) };
                ok = eb.Call(h, "UnlockGAWAssetByAssetName", "SFXGAWAssetsHandler", &u) && u.ReturnValue;
                how = "UnlockGAWAssetByAssetName(" + name + ")";
            } else how = "no asset id or name";
            r.a = ok ? 1 : 0;
            how += ok ? ": unlocked" : ": refused";
        } else how = "no GAW handler";
        r.result = ok ? GalaxyActionCode::Ok : GalaxyActionCode::Failed;
        if (ok && r.a == 1 && f && eb.IsLiveObject(f)) how += SaveSystemOf(f) ? "; the system's record saved" : "; the system's record NOT saved";   // v0.21.2
        Log("GalaxyHelm: " + who + " found " + what + " (" + fpath + "): " + how);
        if (ok && r.a == 1) {
            const std::string line = who + " found a war asset: " + what;
            GameState::Get().SetStatus(line);
            CoopHud::Get().SendChat(line, true);   // the found box on every screen (the user, 11 Nov ~20:05)
        }
    } else if (p.op == GalaxyActionOp::Resource) {
        UObject* planet = eb.FindObjectByPath(full, "BioPlanet");
        bool ok = false;
        std::string how;
        if (planet && eb.IsLiveObject(planet)) {
            if (PlanetScanned(planet)) { ok = true; r.a = 2; how = "already scanned here"; }
            else {
                Parms::PlanetOnSystemScan ps{};
                ps.oScanInstigator = GalaxyView::Get().Camera();
                eb.Call(planet, "OnSystemScan", "BioPlanet", &ps);
                ok = PlanetScanned(planet);
                r.a = ok ? 1 : 0;
                how = std::string("OnSystemScan: ") + (ok ? "scanned" : "still unscanned");
                if (ok) how += SaveSystemOf(planet) ? "; the system's record saved" : "; the system's record NOT saved";   // v0.21.2 (Zion)
                if (ok) HostKeep(full, who, true, 1.0f);   // v0.21.3 (QA 001332: our reopened map read Zion unscanned)
            }
        } else how = "the planet isn't loaded here";
        r.result = ok ? GalaxyActionCode::Ok : GalaxyActionCode::Failed;
        Log("GalaxyHelm: " + who + "'s scan reached " + full + ": " + how);
    } else if (p.op == GalaxyActionOp::Land) {
        HostAskLand(slot, p);                       // v0.21.14 (G1): answered after the host's F7/F8; on yes the host lands by itself
        return;
    } else if (p.op == GalaxyActionOp::Travel) {
        // v0.18.128 (step 4): the ship where the pilot left it, its fuel, and the shared credits its fuel purchases took
        float x = 0, y = 0;
        int ids[3] = { 0, 0, 0 };
        const int got = sscanf(full.c_str(), "%f %f %d %d %d", &x, &y, &ids[0], &ids[1], &ids[2]);
        const bool havePos = got >= 2;
        if (p.a > 0 && havePos) { SetPlotInt(kPlotMapLevel, p.a); SetPlotFloat(kPlotShipX, x); SetPlotFloat(kPlotShipY, y); }
        if (p.a > 0 && got == 5) for (int k = 0; k < 3; ++k) SetPlotInt(kPlotPlace[k], ids[k]);   // v0.18.129
        UObject* inv = Inventory();
        std::string money;
        if (inv && p.b >= 0) Field<float>(inv, InvManager_CurrentFuel) = static_cast<float>(p.b) / 100.0f;
        if (inv && p.c > 0) {
            int32_t& credits = Field<int32_t>(inv, InvManager_Credits);
            const int32_t take = std::min(p.c, std::max(0, credits));
            credits -= take;
            money = ", " + std::to_string(take) + " credits for fuel";
        }
        r.result = GalaxyActionCode::Ok;
        Log("GalaxyHelm: " + who + " left the ship at level " + std::to_string(p.a) + " (" + full + "), fuel " + std::to_string(p.b / 100) + money +
            (havePos ? "" : "; no position"));
    } else {
        Log("GalaxyHelm: " + who + "'s galaxy action " + std::to_string(static_cast<int>(p.op)) + ": not handled yet (declined)");
    }
    net.SendToSlot(slot, CH_WORLD, r, true);
}

// v0.18.129 (docs/LE3/DESIGN_galaxy_map_2026-11-12.md step 5; QA 001198: a landing runs the site's transition and starts the
// mission's war-room briefing on the Normandy, so a pilot's landing is the host's): the land input on the pilot's own map is
// stopped before the game acts on it. SFXGame.txt BioSFHandler_PCGalaxyMap.HandleInputEvent (#20841: in MultiLand mode,
// MOUSE_BUTTON_LEFT_RELEASE -> TestLandingCondition -> AttemptLand) and BioSFHandler_GalaxyMap.HandleInputEvent (the pad:
// BUTTON_A_RELEASE); BioGuiEvents BUTTON_A 15, BUTTON_A_RELEASE 36, MOUSE_BUTTON_LEFT_RELEASE 52. The site is the MultiLand
// mode's LandingSiteFeature (set while the reticle is on it). The host is asked; until the user picks how the host lands
// (coordinator 12 Nov), the host is told to open its own map and land there itself (the ports' option 1).
bool GalaxyHelm::OnMapInput(UObject* gui, void* parms) {
    if (!m_wePilot || !parms) return true;
    const uint8_t ev = *static_cast<const uint8_t*>(parms);
    // v0.18.131 (QA 001205: watcher clicks reached no land input on Runt): the pilot's map input events, for the people session.
    // v0.21.4 (people session 13 Nov: mouse moves, events 2-9, used up the 60 lines within a second): presses and releases only
    if ((ev < 2 || ev > 9) && m_inputLogs < 60) {
        ++m_inputLogs;
        Log("GalaxyHelm: map input event " + std::to_string(ev) + " on " + EngineBridge::Get().NameWithNumber(gui) + " (game mode " +
            std::to_string(EngineBridge::Get().CurrentGameMode()) + ")");
    }
    if (ev != 15 && ev != 36 && ev != 52) return true;
    EngineBridge& eb = EngineBridge::Get();
    if (eb.CurrentGameMode() == 11) return OrbitLandInput(gui, ev);   // v0.21.4 (G1): a mission planet lands from its orbit
    if (eb.CurrentGameMode() != 13) return true;                 // the landing screen (MultiLand)
    UObject* pc = eb.PC();
    UObject* mgr = pc && eb.IsA(pc, "BioPlayerController") ? Field<UObject*>(pc, BioPC_GameModeManager2) : nullptr;
    if (!mgr || !eb.IsLiveObject(mgr)) return true;
    auto& modes = Field<TArray<UObject*>>(mgr, GameModeManager_GameModes);
    UObject* ml = modes.Data && modes.Count > 13 ? modes.Data[13] : nullptr;
    if (!ml || !eb.IsLiveObject(ml) || !eb.IsA(ml, "SFXGameModeMultiLand")) return true;
    UObject* site = Field<UObject*>(ml, MultiLand_LandingSiteFeature);
    if (!site || !eb.IsLiveObject(site)) return true;             // no site under the reticle: the game's own "error" sound
    return AskLand(site, Field<UObject*>(site, Object_Outer), "the MultiLand screen, " + eb.NameWithNumber(gui));
}

// v0.21.4 (people session 13 Nov G1, 21:51:06: Player 2 orbited Utukku and clicked; its own game landed and opened squad selection): a
// mission planet lands from its orbit (game mode 11, camera state 4) with no MultiLand screen. The mouse release runs the screen's
// primary action (BioSFHandler_PCGalaxyMap.HandleInputEvent -> PerformPrimaryAction, a script delegate call that never reaches
// ProcessEvent), which is the planet action (SelectGalaxyItem -> HandleSelectPlanet) when the orbit's button is Land.
bool GalaxyHelm::OrbitLandInput(UObject* gui, uint8_t ev) {
    EngineBridge& eb = EngineBridge::Get();
    if (ev != 52 || !gui || !eb.IsA(gui, "BioSFHandler_PCGalaxyMap")) return true;
    UObject* cam = Field<UObject*>(gui, GalaxyGui_GalaxyCam);
    if (!cam || !eb.IsLiveObject(cam) || Field<int32_t>(cam, GalaxyCam_CurrentState) != 4) return true;
    const uint8_t action = Field<uint8_t>(gui, PCGalaxyGui_PrimaryAction + UIControlState_Action);
    UObject* planet = Field<UObject*>(cam, GalaxyCam_CurrentPlanet);
    if (!planet || !eb.IsLiveObject(planet)) return true;
    if (action != GalaxyAction_PlanetAction) {
        if (m_orbitClickLogs++ < 10)
            Log("GalaxyHelm: a click in orbit of " + GalaxyView::Get().ObjName(planet) + " (the screen's primary action " + std::to_string(action) +
                ", not the planet's action 6): left to our game");
        return true;
    }
    return AskLand(planet, planet, "the orbit's Land click, " + eb.NameWithNumber(gui));
}

bool GalaxyHelm::OnSelectGalaxyItem(UObject* gui) {
    if (!m_wePilot) return true;
    EngineBridge& eb = EngineBridge::Get();
    UObject* cam = gui && eb.IsA(gui, "BioSFHandler_GalaxyMap") ? Field<UObject*>(gui, GalaxyGui_GalaxyCam) : nullptr;
    if (!cam || !eb.IsLiveObject(cam) || Field<int32_t>(cam, GalaxyCam_CurrentState) != 4) return true;
    UObject* planet = Field<UObject*>(cam, GalaxyCam_CurrentPlanet);
    if (!planet || !eb.IsLiveObject(planet)) return true;
    return AskLand(planet, planet, "SelectGalaxyItem in orbit (the pad or the screen's button), " + eb.NameWithNumber(gui));
}

// v0.18.129, v0.21.4: the landing on `target` (a MultiLand site, or the planet itself) is the host's: asked, and stopped here
// v0.21.14 (G1): what the host needs to land there itself (its galaxy map is closed, so the site and the planet may not be loaded
// there): the map's name as SFXGameModeMultiLand.AttemptLand takes it (the site's LandingSiteMapName, else the planet's MapName;
// E:\ME LE 3 DUMP\BioD_Nor_203aGalaxyMap.txt: BioPlanet_0 MapName BioP_KroGru, SFXPlanetFeature_3 LandingSiteMapName BioP_Kro002),
// the site's own transition (FeatureTransition 88, parameter 1 there) and the planet's name for the host's prompt.
// Sent as path "<target>|<map>|<planet name>", a = the transition (-1 none), b = its parameter (no wire change).
namespace {
std::string StrProp(UObject* o, const char* name) {
    EngineBridge& eb = EngineBridge::Get();
    if (!o || !eb.IsLiveObject(o)) return std::string();
    const int32_t off = eb.PropertyOffset(eb.ClassOf(o), name);
    return off > 0 ? EngineBridge::FStringToUtf8(Field<FStringRaw>(o, static_cast<size_t>(off))) : std::string();
}
}

bool GalaxyHelm::AskLand(UObject* target, UObject* planet, const std::string& how, const std::string& noticeMap) {
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    if (now - m_landAskedMs < 3000.0) return false;              // one request per press (press and release)
    m_landAskedMs = now;
    const std::string planetName = planet && eb.IsLiveObject(planet) ? GalaxyView::Get().ObjName(planet) : std::string("the planet");
    if (m_closeForLand) return false;                            // the host already lands for us
    if (m_landAnswerWait && now - m_landAnswerMs < 45000.0) {
        GameState::Get().SetStatus("Still waiting for the host's answer about landing on " + m_landWhere + ".");
        Log("GalaxyHelm: our landing on " + planetName + " stopped here; the host hasn't answered our last request yet (" + how + ")");
        return false;
    }
    const bool site = target && eb.IsLiveObject(target) && eb.IsA(target, "SFXPlanetFeature");
    std::string map = noticeMap != "None" ? noticeMap : std::string();
    if (map.empty() && site) map = StrProp(target, "LandingSiteMapName");
    if (map.empty()) map = StrProp(planet, "MapName");
    GalaxyActionPacket a{};
    a.op = GalaxyActionOp::Land;
    a.requestId = ++m_requestId;
    a.a = site ? Field<int32_t>(target, PlanetFeature_FeatureTransition) : -1;
    a.b = site ? Field<int32_t>(target, PlanetFeature_TransitionParam) : 0;
    const std::string path = eb.FullPath(target, 12);
    CopyToField(a.path, path + "|" + map + "|" + planetName);
    a.pathHash = HashLower(path);
    NetManager::Get().SendToHost(CH_WORLD, a, true);
    m_landAnswerWait = true;
    m_landAnswerMs = now;
    m_landWhere = planetName;
    GameState::Get().SetStatus("Asking the host to land on " + planetName + ". If the host agrees, the Normandy lands there by itself.");
    Log("GalaxyHelm: our landing on " + planetName + " (" + path + ", map '" + map + "', transition " + std::to_string(a.a) + "/" + std::to_string(a.b) +
        ") stopped here; asked the host to land there (" + how + ")");
    return false;
}

void GalaxyHelm::HoldLanding(double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (UObject* cam = GalaxyView::Get().Camera()) {
        UObject* p = eb.IsLiveObject(cam) && Field<int32_t>(cam, GalaxyCam_CurrentState) == 4 ? Field<UObject*>(cam, GalaxyCam_CurrentPlanet) : nullptr;
        if (p && eb.IsLiveObject(p)) m_orbitPlanet = p;
    }
    if (m_landEvt && (m_landEpoch != eb.WorldEpoch() || !eb.IsLiveObject(m_landEvt))) { m_landEvt = nullptr; m_landLinks.clear(); }
    if (!m_landEvt) {
        if (now < m_landFindMs) return;
        m_landFindMs = now + 5000.0;                       // a GObjects walk: not every tick
        UObject* e = eb.FindObjectByPath(kLandingEvent, "BioSeqEvt_GalaxyMap");
        const std::string what = e && eb.IsLiveObject(e) ? EngineBridge::FStringToUtf8(Field<FStringRaw>(e, GalaxyMapEvt_sEvent)) : std::string();
        if (what != "PlanetLanding") {
            if (!m_landMissLogged) {
                m_landMissLogged = true;
                Log(std::string("GalaxyHelm: the CIC's landing notice isn't here (") + (e ? "sEvent '" + what + "'" : std::string("not loaded")) +
                    "); a landing on our map is NOT held");
            }
            return;
        }
        m_landEvt = e;
        m_landEpoch = eb.WorldEpoch();
        m_landCount = Field<int32_t>(e, SeqEvent_TriggerCount);
        m_landLinks.clear();
        auto& outs = Field<TArray<uint8_t>>(e, SeqOp_OutputLinks);
        for (int i = 0; outs.Data && i < std::min(outs.Count, 8); ++i) {
            uint32_t& f = Field<uint32_t>(outs.Data + static_cast<size_t>(i) * SeqOutputLink_Stride, SeqOutputLink_Flags);
            if (!(f & SeqOutputLink_bDisabled)) { f |= SeqOutputLink_bDisabled; m_landLinks.push_back(i); }
        }
        Log("GalaxyHelm: our map's landing notice " + eb.NameWithNumber(e) + " (PlanetLanding, count " + std::to_string(m_landCount) + ") held: " +
            std::to_string(m_landLinks.size()) + " output(s) off while we fly; a landing here asks the host");
    }
    const int32_t c = Field<int32_t>(m_landEvt, SeqEvent_TriggerCount);
    if (c <= m_landCount) return;
    m_landCount = c;
    const std::string param = eb.FNameToString(Field<FNameRaw>(m_landEvt, GalaxyMapEvt_EventParameter));
    UObject* planet = m_orbitPlanet && eb.IsLiveObject(m_orbitPlanet) ? m_orbitPlanet : nullptr;
    if (!planet) {
        Log("GalaxyHelm: our map fired its landing notice (count " + std::to_string(c) + ", parameter " + param + ") with no orbited planet known; held here, nothing asked");
        GameState::Get().SetStatus("Landing is the host's: ask the host to land.");
        return;
    }
    m_landAskedMs = 0;   // this is the landing itself: asked even if a click just asked
    // v0.21.14: a site's landing (MultiLand) ran its transition here first; the site goes along so the host runs it too
    UObject* target = planet;
    if (UObject* pc = eb.PC(); pc && eb.IsA(pc, "BioPlayerController")) {
        UObject* mgr = Field<UObject*>(pc, BioPC_GameModeManager2);
        if (mgr && eb.IsLiveObject(mgr)) {
            auto& modes = Field<TArray<UObject*>>(mgr, GameModeManager_GameModes);
            UObject* ml = modes.Data && modes.Count > 13 ? modes.Data[13] : nullptr;
            UObject* s = ml && eb.IsLiveObject(ml) && eb.IsA(ml, "SFXGameModeMultiLand") ? Field<UObject*>(ml, MultiLand_LandingSiteFeature) : nullptr;
            if (s && eb.IsLiveObject(s) && eb.IsA(s, "SFXPlanetFeature") && Field<UObject*>(s, Object_Outer) == planet) target = s;
        }
    }
    AskLand(target, planet, "our map's landing notice PlanetLanding, count " + std::to_string(c) + ", parameter " + param + "; its chain held", param);
}

void GalaxyHelm::RestoreLanding() {
    EngineBridge& eb = EngineBridge::Get();
    if (m_landEvt && m_landEpoch == eb.WorldEpoch() && eb.IsLiveObject(m_landEvt)) {
        auto& outs = Field<TArray<uint8_t>>(m_landEvt, SeqOp_OutputLinks);
        for (int i : m_landLinks)
            if (outs.Data && i < outs.Count)
                Field<uint32_t>(outs.Data + static_cast<size_t>(i) * SeqOutputLink_Stride, SeqOutputLink_Flags) &= ~SeqOutputLink_bDisabled;
        if (!m_landLinks.empty()) Log("GalaxyHelm: our map's landing notice is ours again (" + std::to_string(m_landLinks.size()) + " output(s) on)");
    }
    m_landEvt = nullptr;
    m_landLinks.clear();
    m_landFindMs = 0;
}

// v0.21.14 (G1; the user 18 Nov ~09:20, DECISIONS ab09a62b: ME3 lands by itself when the host accepts a client's landing, as ME1's
// H4(a)). The host's F7/F8 prompt; on yes the pilot is told (its map closes and gives the helm back: its Travel packet puts the
// ship at the planet here first), then HostLandTick lands as the game's own landing does. E:\ME LE 3 DUMP\SFXGame.txt #28826
// SFXGameModeMultiLand.AttemptLand: the site's PerformTransition (BioWorldInfo.ExecuteStateTransition(FeatureTransition,
// FeatureTransitionParameter)), then the galaxy camera's TriggerEvent('PlanetLanding', MapName), which is the CIC's Kismet notice
// (BioD_Nor_203CIC.txt #1370 BioSeqEvt_GalaxyMap_5, sEvent PlanetLanding, EventParameter -> SeqVar_Name_0). Its chain needs no open
// map: SeqAct_Log_7 -> Gate_7 (one shot) -> BioToggleCinematicMode_9 -> SetBool_0 -> SFXSeqAct_CloseGalaxyMap_0 ->
// BioSeqAct_PMExecuteTransition_4 -> NonLanding_Selection, which compares the name with its own missions (Biop_Kro001, Biop_Kro002,
// BioP_NorGth, BioP_CitHub, Biop_End001, Biop_Cat002, Biop_Cat004) and otherwise Load Map: BlackScreen_5 -> re_MapTransition(Map)
// -> BioP_Nor.txt #1673 Area_transition (the game's own map change).
void GalaxyHelm::HostAskLand(uint8_t slot, const GalaxyActionPacket& p) {
    NetManager& net = NetManager::Get();
    const std::string full = SafeString(p.path);
    const size_t b1 = full.find('|');
    const size_t b2 = b1 == std::string::npos ? std::string::npos : full.find('|', b1 + 1);
    const std::string target = full.substr(0, b1);
    const std::string map = b1 == std::string::npos ? std::string() : full.substr(b1 + 1, b2 == std::string::npos ? std::string::npos : b2 - b1 - 1);
    std::string where = b2 == std::string::npos ? std::string() : full.substr(b2 + 1);
    if (where.empty() || where == "the planet") where = "a planet";
    const std::string who = net.SlotName(slot);
    GalaxyActionResultPacket r{};
    r.op = GalaxyActionOp::Land;
    r.requestId = p.requestId;
    if (m_pendingLand.on || map.empty()) {
        r.result = map.empty() ? GalaxyActionCode::Failed : GalaxyActionCode::Busy;
        net.SendToSlot(slot, CH_WORLD, r, true);
        if (map.empty()) GameState::Get().SetStatus(who + " wants to land on " + where + ": open the galaxy map and land there to go.");
        Log("GalaxyHelm: " + who + " wants to land on " + where + " (" + target + "): " + (map.empty() ? "no map name came with it" : "a landing is already under way"));
        return;
    }
    const uint8_t requestId = p.requestId;
    const int32_t transition = p.a, param = p.b;
    const std::string what = "land on " + where + ": on yes the Normandy lands there at once";
    const bool asked = KismetSync::Get().AskHostPrompt(slot, what, [this, slot, requestId, target, map, where, transition, param](bool yes) {
        NetManager& net2 = NetManager::Get();
        const std::string who2 = net2.SlotName(slot);
        GalaxyActionResultPacket res{};
        res.op = GalaxyActionOp::Land;
        res.requestId = requestId;
        if (!yes || m_pendingLand.on) {
            res.result = yes ? GalaxyActionCode::Busy : GalaxyActionCode::Declined;
            Log("GalaxyHelm: we " + std::string(yes ? "accepted, but a landing is already under way for" : "declined") + " " + who2 + "'s landing on " + where);
            if (!yes) GameState::Get().SetStatus("You declined " + who2 + "'s landing on " + where + ".");
        } else {
            res.result = GalaxyActionCode::Ok;
            m_pendingLand = PendingLand{};
            m_pendingLand.on = true;
            m_pendingLand.slot = slot;
            m_pendingLand.requestId = requestId;
            m_pendingLand.target = target;
            m_pendingLand.map = map;
            m_pendingLand.where = where;
            m_pendingLand.transition = transition;
            m_pendingLand.param = param;
            m_pendingLand.sinceMs = EngineBridge::NowMs();
            GameState::Get().SetStatus("Landing on " + where + " for " + who2 + ": the Normandy lands there in a few seconds.");
            CoopHud::Get().SendChat("The host accepted " + who2 + "'s landing: the Normandy lands on " + where + ".", true);
            Log("GalaxyHelm: we accepted " + who2 + "'s landing on " + where + " (map '" + map + "', transition " + std::to_string(transition) + "/" +
                std::to_string(param) + "); we land once their map has closed and the helm is back");
        }
        if (net2.IsSlotReady(slot)) net2.SendToSlot(slot, CH_WORLD, res, true);
    }, HubUseGroup::Mission);
    if (!asked) {
        r.result = GalaxyActionCode::Busy;
        net.SendToSlot(slot, CH_WORLD, r, true);
    }
    Log("GalaxyHelm: " + who + " wants to land on " + where + " (" + target + ", map '" + map + "', transition " + std::to_string(transition) + "/" +
        std::to_string(param) + "): " + (asked ? "asking us (F7/F8)" : "we are busy; told them"));
}

// v0.21.45 (X1, the coordinator 8 Dec: the host's own landings too): every landing, the host's own map or ours for a pilot,
// runs the CIC's PlanetLanding notice (kLandingEvent, the galaxy camera's TriggerEvent); a rise in its count starts the window
// in which CutsceneWatch counts the host's scenes as the mission's start. Found once per world, then only its count is read.
void GalaxyHelm::HostLandWatch(double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (m_landWatchEpoch != eb.WorldEpoch() || (now - m_landWatchFindMs > 15000.0 && !m_landWatchEvt)) {
        m_landWatchEpoch = eb.WorldEpoch();
        m_landWatchFindMs = now;
        m_landWatchEvt = nullptr;
        UObject* e = eb.FindObjectByPath(kLandingEvent, "BioSeqEvt_GalaxyMap");
        if (e && eb.IsLiveObject(e) && EngineBridge::FStringToUtf8(Field<FStringRaw>(e, GalaxyMapEvt_sEvent)) == "PlanetLanding") {
            m_landWatchEvt = e;
            m_landWatchCount = Field<int32_t>(e, SeqEvent_TriggerCount);
        }
    }
    if (!m_landWatchEvt || !eb.IsLiveObject(m_landWatchEvt) || !eb.IsA(m_landWatchEvt, "BioSeqEvt_GalaxyMap")) { m_landWatchEvt = nullptr; return; }
    const int32_t c = Field<int32_t>(m_landWatchEvt, SeqEvent_TriggerCount);
    if (c > m_landWatchCount) {
        m_landedMs = now;
        m_landWatchRiseMs = now;   // v0.21.46: HostLandTick's check
        Log("GalaxyHelm: the CIC's landing notice ran (count " + std::to_string(m_landWatchCount) + " -> " + std::to_string(c) +
            "); the next 3 min of host scenes are the mission's start (every player watches)");
    }
    m_landWatchCount = c;
}

void GalaxyHelm::HostLandTick(double now) {
    PendingLand& L = m_pendingLand;
    if (!L.on) return;
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    if (L.fired) {
        // v0.21.15 (001533: a mission planet's landing opens squad selection on the Normandy itself, no new world, and the 30 s
        // check called that a failure): any change of our game mode after the notice (its chain's cinematic mode, the squad
        // screen, the loading) is the landing under way
        const int mode = eb.CurrentGameMode();
        if (eb.WorldEpoch() != L.epoch || mode != L.modeAtFire) {
            L.on = false;
            // v0.21.46 (automation item 5): the v0.21.45 landing watch, which every landing's X1 window rests on, saw this one too
            COOP_EXPECT_MSG(m_landWatchRiseMs >= L.firedMs, "V2145-1", "our automatic landing on " + L.where +
                            " is under way, but the landing watch saw no PlanetLanding notice after it fired (" + (m_landWatchEvt ? "event found" : "event not found") + ")");
            m_landedMs = now;   // v0.21.44: the mission's start scenes after it pull every player in (CutsceneWatch, X1)
            // v0.21.17 (ME3 people session 26 Nov, A1 note: "the host sees 'Landing on Utukku' even after the mission starts"):
            // the "Landing on ..." wait pop-up stays up until the status changes, and a mission landing loads no new world
            // before squad selection; the landing under way is a status of its own (no "...", it goes after its time)
            GameState::Get().SetStatus("Landed on " + L.where + " (" + net.SlotName(L.slot) + "'s request).");
            Log("GalaxyHelm: our landing on " + L.where + " is under way (" +
                (eb.WorldEpoch() != L.epoch ? std::string("a new world") : "game mode " + std::to_string(L.modeAtFire) + " -> " + std::to_string(mode)) + ")");
        } else if (now - L.firedMs > 30000.0) {
            HostLandFailed("its landing notice ran, but no map change followed in 30 s");
        }
        return;
    }
    const bool helmFree = m_pilot == 0xFF;
    if (!helmFree && now - L.sinceMs < 15000.0) return;       // the pilot's map closes (3 s) and gives the helm back
    if (!helmFree) HostSetPilot(0xFF, (net.SlotName(m_pilot) + "'s map didn't close for our landing in 15 s").c_str());
    if (now - L.sinceMs < 1000.0) return;                     // the pilot's Travel packet is in before the helm comes back
    std::string how;
    // v0.21.43 (me3-qa 002032: the host sat on the CIC with "Loading" for 2 min 40 s after Kro002's landing notice): a site
    // whose mission starts with a war-room intro (BioD_Nor_203CIC NonLanding_Selection.Kro002_Start: black screen, loading
    // movie, teleport to the bridge) needs the intro's levels (biod_nor_204awarroom, biod_nor_204kro002_intro), which the
    // galaxy map loads when it opens (Handle_WarRoom_Streaming, by plot). The pilot's map loaded them on its own screen; ours
    // never opened, so we run that preload first and fire the landing once nothing is left loading (at most 20 s)
    if (L.preloadMs == 0) {
        L.preloadMs = now;
        std::string pre;
        const bool ran = HostPreloadWarRoom(pre);
        Log("GalaxyHelm: before our landing on " + L.where + ": the galaxy map's war-room preload " + pre +
            (ran ? "; landing once the levels have loaded" : ""));
        if (ran) return;
    } else {
        const int pending = PendingStreamingLoads();
        if (pending > 0 && now - L.preloadMs < kPreloadMaxMs) return;
        char pl[96];
        if (pending > 0) snprintf(pl, sizeof(pl), "%d level(s) still loading after 20 s; landing anyway", pending);
        else snprintf(pl, sizeof(pl), "done in %.1f s", (now - L.preloadMs) / 1000.0);
        Log(std::string("GalaxyHelm: war-room preload ") + pl);
        // v0.21.46 (automation item 5): the v0.21.43 fix holds: the preloaded levels are in before the landing fires
        COOP_EXPECT_MSG(pending == 0, "V2114-3", std::to_string(pending) + " war-room level(s) still loading 20 s into the preload (landing on " + L.where + ")");
    }
    if (!HostLandNow(how)) { HostLandFailed(how); return; }
    L.fired = true;
    L.firedMs = now;
    L.epoch = eb.WorldEpoch();
    GameState::Get().SetStatus("Landing on " + L.where + " (" + net.SlotName(L.slot) + "'s request)...");
    Log("GalaxyHelm: automatic landing on " + L.where + " for " + net.SlotName(L.slot) + ": " + how);
}

// v0.21.43: fires the CIC's war-room preload sequence as the galaxy map does when it opens; false if it isn't loaded or didn't run
bool GalaxyHelm::HostPreloadWarRoom(std::string& how) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* e = eb.FindObjectByPath(kWarRoomPreloadEvent, "SeqEvent_SequenceActivated");
    if (!e || !eb.IsLiveObject(e)) {
        UObject* seq = eb.FindObjectByPath(kWarRoomPreloadSeq, "Sequence");
        if (!seq || !eb.IsLiveObject(seq)) { how = "isn't loaded here (skipped)"; return false; }
        Parms::ForceActivateInput f{ 0 };
        const bool ok = eb.Call(seq, "ForceActivateInput", "SequenceOp", &f);
        how = std::string("sequence's In ") + (ok ? "activated" : "NOT activated");
        return ok;
    }
    const int32_t before = Field<int32_t>(e, SeqEvent_TriggerCount);
    uint32_t& flags = Field<uint32_t>(e, SeqEvent_Flags);
    flags |= SeqEvent_bEnabled;
    UObject* pawn = eb.PlayerPawn();
    Parms::CheckActivate p{};
    p.inOriginator = eb.WorldInfo();
    p.inInstigator = pawn;
    p.ActivateIndices = { nullptr, 0, 0 };
    p.bSFXForceThisFrame = 1;
    eb.Call(e, "CheckActivate", "SequenceEvent", &p);
    const int32_t after = Field<int32_t>(e, SeqEvent_TriggerCount);
    const bool ok = p.ReturnValue != 0 || after > before;
    how = eb.NameWithNumber(e) + (ok ? " fired (count " + std::to_string(before) + " -> " + std::to_string(after) + ")" : " did NOT fire") +
          ", " + std::to_string(PendingStreamingLoads()) + " level(s) loading";
    return ok;
}

int GalaxyHelm::PendingStreamingLoads() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    if (!wi || !eb.IsLiveObject(wi)) return 0;
    auto& levels = Field<TArray<UObject*>>(wi, WorldInfo_StreamingLevels);
    int n = 0;
    for (int i = 0; levels.Data && i < std::min(levels.Count, 512); ++i) {
        UObject* l = levels.Data[i];
        if (!l || !eb.IsLiveObject(l)) continue;
        const uint32_t f = Field<uint32_t>(l, LevelStreaming_Flags);
        if ((f & LevelStreaming_bShouldBeLoaded) && (!Field<UObject*>(l, LevelStreaming_LoadedLevel) || (f & LevelStreaming_bHasLoadRequestPending))) ++n;
    }
    return n;
}

// v0.21.276: a map's name by the game's own routine: any spelling, made if it isn't there yet
static bool GameName(const std::string& text, FNameRaw& out) {
    static const uint8_t kStart[] = { 0x40, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x44, 0x89, 0x4C, 0x24, 0x20, 0x48, 0x8B, 0xD9, 0x45, 0x8B, 0xC8, 0x45, 0x33, 0xC0, 0xE8 };
    const auto at = reinterpret_cast<const uint8_t*>(GetModuleHandleW(nullptr)) + RVA_FNameFromText;
    if (text.empty() || text.size() > 120 || IsBadReadPtr(at, sizeof(kStart)) || std::memcmp(at, kStart, sizeof(kStart)) != 0) return false;
    for (char c : text) if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_') return false;   // a map's name
    const std::wstring wide(text.begin(), text.end());
    FNameRaw n{};
    using Fn = FNameRaw* (*)(FNameRaw*, const wchar_t*, int32_t, int32_t);
    reinterpret_cast<Fn>(reinterpret_cast<uintptr_t>(at))(&n, wide.c_str(), 1, 1);
    if (_stricmp(EngineBridge::Get().FNameToString(n).c_str(), text.c_str()) != 0) return false;
    out = n;
    return true;
}

bool GalaxyHelm::HostLandNow(std::string& how) {
    EngineBridge& eb = EngineBridge::Get();
    PendingLand& L = m_pendingLand;
    UObject* e = eb.FindObjectByPath(kLandingEvent, "BioSeqEvt_GalaxyMap");
    const std::string what = e && eb.IsLiveObject(e) ? EngineBridge::FStringToUtf8(Field<FStringRaw>(e, GalaxyMapEvt_sEvent)) : std::string();
    if (what != "PlanetLanding") { how = "the CIC's landing notice isn't loaded here"; return false; }
    // the map's name as an FName: FNames match without case in the game, our lookup with it, so the usual spellings are tried
    // (the dump has BioP_KroGru, Biop_Kro001, biop_omg001)
    std::vector<std::string> tries{ L.map };
    const std::string low = [&] { std::string s = L.map; for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); return s; }();
    if (low.rfind("biop_", 0) == 0)
        for (const char* pre : { "BioP_", "Biop_", "biop_", "BIOP_" }) tries.push_back(pre + L.map.substr(5));
    tries.push_back(low);
    FNameRaw name{};
    std::string used;
    if (GameName(L.map, name)) used = eb.FNameToString(name);   // v0.21.276
    for (size_t i = 0; used.empty() && i < tries.size(); ++i)
        if (eb.FindName(tries[i].c_str(), name)) used = tries[i];
    if (used.empty()) { how = "the map's name '" + L.map + "' isn't in our game's name table"; return false; }
    std::string trans = "no transition";
    if (L.transition >= 0) {
        UObject* wi = eb.WorldInfo();
        Parms::ExecuteStateTransition st{ L.transition, L.param };
        const bool ran = wi && eb.IsLiveObject(wi) && eb.IsA(wi, "BioWorldInfo") && eb.Call(wi, "ExecuteStateTransition", "BioWorldInfo", &st);
        trans = "transition " + std::to_string(L.transition) + "/" + std::to_string(L.param) + (ran ? " run" : " NOT run");
    }
    Field<FNameRaw>(e, GalaxyMapEvt_EventParameter) = name;
    L.modeAtFire = eb.CurrentGameMode();          // v0.21.15
    const int32_t before = Field<int32_t>(e, SeqEvent_TriggerCount);
    uint32_t& flags = Field<uint32_t>(e, SeqEvent_Flags);
    const bool wasEnabled = (flags & SeqEvent_bEnabled) != 0;
    flags |= SeqEvent_bEnabled;
    UObject* pawn = eb.PlayerPawn();
    UObject* origins[2] = { eb.WorldInfo(), pawn };
    bool ok = false;
    for (int i = 0; i < 2 && !ok; ++i) {
        Parms::CheckActivate p{};
        p.inOriginator = origins[i];
        p.inInstigator = pawn;
        p.bTest = 0;
        p.ActivateIndices = { nullptr, 0, 0 };
        p.bPushTop = 0;
        p.bSFXForceThisFrame = 1;
        eb.Call(e, "CheckActivate", "SequenceEvent", &p);
        ok = p.ReturnValue != 0 || Field<int32_t>(e, SeqEvent_TriggerCount) > before;
    }
    if (!ok && !wasEnabled) flags &= ~SeqEvent_bEnabled;
    how = std::string("our landing notice ") + eb.NameWithNumber(e) + " with '" + used + "' (" + trans + "): " +
          (ok ? "fired (count " + std::to_string(before) + " -> " + std::to_string(Field<int32_t>(e, SeqEvent_TriggerCount)) + ")" : "did NOT fire") +
          (wasEnabled ? "" : " (it was disabled)");
    return ok;
}

// the landing couldn't run here: the host lands from its own map as before v0.21.14, and the pilot is told
void GalaxyHelm::HostLandFailed(const std::string& how) {
    NetManager& net = NetManager::Get();
    PendingLand& L = m_pendingLand;
    const std::string who = net.SlotName(L.slot);
    Log("GalaxyHelm: automatic landing on " + L.where + " for " + who + " FAILED: " + how);
    GameState::Get().SetStatus("Our game couldn't land on " + L.where + " by itself: open the galaxy map and land there to go.");
    CoopHud::Get().SendChat("The host's game couldn't land on " + L.where + " by itself; the host lands from its own galaxy map.", true);
    if (net.IsSlotReady(L.slot)) {
        GalaxyActionResultPacket res{};
        res.op = GalaxyActionOp::Land;
        res.requestId = L.requestId;
        res.result = GalaxyActionCode::Failed;
        net.SendToSlot(L.slot, CH_WORLD, res, true);
    }
    L.on = false;
}

// client: the host's answer about our landing
void GalaxyHelm::ClientLandAnswer(const GalaxyActionResultPacket& r) {
    m_landAnswerWait = false;
    const std::string where = m_landWhere.empty() ? std::string("the planet") : m_landWhere;
    if (r.result == GalaxyActionCode::Ok) {
        m_closeForLand = true;
        m_closeForLandMs = EngineBridge::NowMs();
        m_closeTries = 1;
        GameState::Get().SetStatus("The host agreed: the Normandy lands on " + where + ". Your galaxy map closes.");
        if (m_wePilot && InGalaxyMode()) CloseOwnMap("the host accepted our landing; it lands for us", 1);
        else Log("GalaxyHelm: the host accepted our landing on " + where + "; our map is already closed");
    } else if (r.result == GalaxyActionCode::Declined) {
        GameState::Get().SetStatus("The host declined landing on " + where + ".");
    } else if (r.result == GalaxyActionCode::Busy) {
        GameState::Get().SetStatus("The host couldn't be asked about landing on " + where + " now (another request is open or the host is in a scene). Try again.");
    } else {
        m_closeForLand = false;
        GameState::Get().SetStatus("The host's game couldn't land on " + where + " by itself: the host lands from its own galaxy map.");
    }
}

void GalaxyHelm::HostKeep(const std::string& path, const std::string& who, bool planet, float level) {
    for (Kept& k : m_kept)
        if (k.planet == planet && k.path == path) { k.level = std::max(k.level, level); k.who = who; return; }
    if (m_kept.size() >= 64) m_kept.erase(m_kept.begin());
    Kept k;
    k.path = path;
    k.who = who;
    k.planet = planet;
    k.level = level;
    m_kept.push_back(k);
}

// v0.21.3 (QA 001332): every 2 s while the host's own map is open, a kept scan or alert the map lost is set again there, through
// the game's own calls (BioPlanet.SetSystemScannedState, SFXSystem.SetReaperAlertLevel), and the system's record written
void GalaxyHelm::HostReapplyKept() {
    EngineBridge& eb = EngineBridge::Get();
    for (Kept& k : m_kept) {
        UObject* o = eb.FindObjectByPath(k.path, k.planet ? "BioPlanet" : "SFXSystem");
        if (!o || !eb.IsLiveObject(o)) continue;
        const std::string name = GalaxyView::Get().ObjName(o);
        if (k.planet) {
            if (PlanetScanned(o)) continue;
            Parms::SetSystemScannedState s{ 1 };
            eb.Call(o, "SetSystemScannedState", "BioPlanet", &s);
            const bool ok = PlanetScanned(o);
            const bool saved = ok && SaveSystemOf(o);
            if (k.logs++ < 3)
                Log("GalaxyHelm: our map had " + name + " unscanned; " + k.who + "'s scan set again here: " +
                    (ok ? "scanned" : "still unscanned") + (saved ? "; the system's record saved" : ""));
        } else {
            const float now = Field<float>(o, System_ReaperAlertLevel);
            if (now + 0.5f >= k.level) continue;
            Parms::SetReaperAlertLevel s{};
            s.fLevel = k.level;
            const bool ok = eb.Call(o, "SetReaperAlertLevel", "SFXSystem", &s);   // the GUI's alert bar and SetSaveData
            if (k.logs++ < 3) {
                char b[96];
                snprintf(b, sizeof(b), "Reaper alert %.2f -> %.2f", now, Field<float>(o, System_ReaperAlertLevel));
                Log("GalaxyHelm: our map had " + name + "'s " + b + ", " + k.who + "'s kept alert set again here" +
                    (ok ? std::string() : std::string(": SetReaperAlertLevel FAILED")));
            }
        }
    }
}

void GalaxyHelm::OnSessionEnded() {
    RestoreStoryFinds();                          // v0.21.2
    RestoreLanding();                             // v0.21.7
    m_orbitPlanet = nullptr;
    m_caughtSystem = m_alertSystem = nullptr;
    m_alertSent = -1.0f;
    if (m_wePilot) { KismetSync::Get().SetHelmLocal(false); WorldSync::Get().SetKeepGalaxyLevels(false); }
    if (m_hostGated) KismetSync::Get().GateHostGalaxyUses(false);
    m_pilot = 0xFF;
    m_wePilot = m_asked = m_mapSeen = m_hostGated = false;
    m_pendingLand = PendingLand{};                // v0.21.14
    m_landAnswerWait = m_closeForLand = false;
    m_findsSystem = nullptr;
    m_scanned.clear();
    m_unlocked.clear();
}

} // namespace ME3Coop
