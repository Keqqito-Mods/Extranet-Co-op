#include "GalaxyView.hpp"

#include <cstring>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Util/Validation.hpp"
#include "GalaxyHelm.hpp"
#include "GameState.hpp"
#include "PlotSync.hpp"
#include "WorldSync.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <sstream>
#include <vector>

namespace ME3Coop {

using namespace Sdk;

// v0.18.117 (QA 001120: the orbit view is game mode 12, so the host sent "left the map" while it orbited Tuchanka):
// EGameModes 11 Galaxy, 12 Orbital, 13 MultiLand (SFXGame.txt SFXGameModeManager.IsInAnInteractiveGalaxyMode); 8 Cinematic
// comes between them (the map's own transitions), so "left" is sent only after 3 s outside all three.
static constexpr int kGameModeGalaxy = 11, kGameModeOrbital = 12, kGameModeMultiLand = 13;
static bool IsGalaxyMode(int m) { return m == kGameModeGalaxy || m == kGameModeOrbital || m == kGameModeMultiLand; }

GalaxyView& GalaxyView::Get() {
    static GalaxyView instance;
    return instance;
}

void GalaxyView::Initialize() {
    NetManager::Get().RegisterHandler(PacketType::GalaxyState, [this](uint8_t slot, const uint8_t* d, size_t) {
        NetManager& net = NetManager::Get();
        GalaxyStatePacket p; memcpy(&p, d, sizeof(p));
        // v0.18.126 (DESIGN_galaxy_map_2026-11-12 step 2): a client pilot's own state comes to the host (protocol 458), which shows
        // it and passes it on; only from the slot that holds the helm (the slot from the connection)
        const uint8_t pilot = GalaxyHelm::Get().Pilot();
        if (net.IsHost()) {
            if (slot == 0 || slot != pilot) return;
            net.Broadcast(CH_WORLD, p, p.active == 0, slot);
        } else if (!net.IsClient()) {
            return;
        }
        const bool clientPilot = pilot != 0xFF && pilot != 0;
        const std::string who = clientPilot ? "Player " + std::to_string(pilot + 1) : std::string("the host");
        if (!p.active) {
            if (!m_clientLine.empty()) Log("GalaxyView: " + who + " left the galaxy map");
            m_clientLine.clear();
            m_title.clear();
            return;
        }
        const std::string line = LineFor(p);
        if (m_clientLine.empty()) Log("GalaxyView: " + who + " is on the galaxy map (" + line + ")");
        m_clientLine = line;
        m_title = clientPilot ? "PLAYER " + std::to_string(pilot + 1) + " ON THE GALAXY MAP" : std::string();
    });
}

// v0.18.117 (QA 001120: state 1 and no names while the map showed a Tuchanka orbit): the first BioCameraBehaviorGalaxy in
// GObjects was not the live one. The game reads SFXGameModeGalaxy(GameModeManager2.GameModes[11]).GalaxyCam everywhere
// (SFXGame.txt BioSFHandler_GalaxyMap, SFXGameModeOrbital/MultiLand), so this does too, fresh each time.
UObject* GalaxyView::FindGalaxyCamera() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    if (!pc || !eb.IsA(pc, "BioPlayerController")) return nullptr;
    UObject* mgr = Field<UObject*>(pc, BioPC_GameModeManager2);
    if (!mgr || !eb.IsLiveObject(mgr)) return nullptr;
    auto& modes = Field<TArray<UObject*>>(mgr, GameModeManager_GameModes);
    UObject* mode = modes.Data && modes.Count > kGameModeGalaxy ? modes.Data[kGameModeGalaxy] : nullptr;
    if (!mode || !eb.IsLiveObject(mode) || !eb.IsA(mode, "SFXGameModeGalaxy")) return nullptr;
    UObject* cam = Field<UObject*>(mode, GameModeGalaxy_GalaxyCam);
    return cam && eb.IsLiveObject(cam) && eb.IsA(cam, "BioCameraBehaviorGalaxy") ? cam : nullptr;
}

std::string GalaxyView::NameOf(UObject* obj) {
    if (!obj || EngineBridge::Get().IsPendingKill(obj)) return {};
    std::string s;
    WorldSync::Get().ResolveTlk(Field<int32_t>(obj, GalaxyObject_DisplayName), s);
    return s.empty() ? std::string(EngineBridge::Get().Name(obj)) : s;
}

// v0.18.115 (the user's request 11 Nov): "Orbiting <planet>", "Scanning <planet or system>", "Flying through <...>"
std::string GalaxyView::LineFor(const GalaxyStatePacket& p) {
    const std::string cluster = SafeString(p.cluster), sys = SafeString(p.system), planet = SafeString(p.planet);
    std::string where = sys;                                    // the place around it, for orbit and scan lines
    if (!cluster.empty()) where += (where.empty() ? "" : ", ") + cluster;
    auto around = [&](const std::string& s) { return where.empty() || s == where ? s : s + " (" + where + ")"; };
    switch (p.active) {
    case kGalaxyOrbiting: return planet.empty() ? "Orbiting a planet" + (where.empty() ? std::string() : " in " + where) : around("Orbiting " + planet);
    case kGalaxyScanning:
        if (!planet.empty()) return around("Scanning " + planet);
        return sys.empty() ? std::string("Scanning") : "Scanning " + sys + (cluster.empty() ? "" : " (" + cluster + ")");
    case kGalaxyFlying:
        if (!sys.empty()) return "Flying through " + sys + (cluster.empty() ? "" : " (" + cluster + ")");
        return "Flying through " + (cluster.empty() ? std::string("the galaxy") : cluster);
    default: {                                                  // kGalaxyOn: no detail (the line before v0.18.115)
        std::string line = cluster;
        if (!sys.empty()) line += (line.empty() ? "" : " > ") + sys;
        if (!planet.empty()) line += (line.empty() ? "" : " > ") + planet;
        return line.empty() ? std::string("travelling") : line;
    }
    }
}

void GalaxyView::Tick() {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    if (m_watchUntilMs > 0) WatchTick(EngineBridge::NowMs());   // v0.18.118: the galaxywatch probe, with or without a session
    // v0.18.126 (step 2): the sender is the host, or the client that holds the helm (its own map); while a client flies the host's
    // own map is closed (GalaxyHelm), so the host sends nothing of its own then
    const uint8_t pilot = GalaxyHelm::Get().Pilot();
    const bool clientPilots = pilot != 0xFF && pilot != 0;
    const bool hostSends = net.IsHost() && net.ConnectedClientCount() > 0 && !clientPilots;
    const bool weSend = net.IsClient() && net.IsHandshaken() && (GalaxyHelm::Get().WePilot() || m_hostActive);
    if (net.IsHost() && !clientPilots && !m_clientLine.empty()) {   // the pilot is gone (its Release may come before its last state)
        m_clientLine.clear();
        m_title.clear();
        GalaxyStatePacket off{};
        net.Broadcast(CH_WORLD, off, true);
        Log("GalaxyView: the pilot left the galaxy map; told the clients");
    }
    if ((!hostSends && !weSend) || !GameState::Get().Settings().galaxyView.load()) return;
    auto send = [&](const GalaxyStatePacket& pk, bool reliable) {
        if (net.IsHost()) net.Broadcast(CH_WORLD, pk, reliable);
        else net.SendToHost(CH_WORLD, pk, reliable);
    };
    const double now = EngineBridge::NowMs();
    const bool galaxy = eb.InGame() && IsGalaxyMode(eb.CurrentGameMode());
    if (galaxy) m_lastGalaxyMs = now;
    if (!galaxy) {
        if (m_hostActive && now - m_lastGalaxyMs < 3000.0) return;   // v0.18.117: a transition between the map's modes
        if (m_hostActive) {
            Log(std::string("GalaxyView: ") + (net.IsHost() ? "the host" : "we") + " left the galaxy map (game mode " + std::to_string(eb.CurrentGameMode()) + ")");
            m_hostActive = false;
            m_lastSent.clear();
            GalaxyStatePacket p{};
            send(p, true);
        }
        return;
    }
    if (now < m_nextSendMs) return;
    m_nextSendMs = now + 1000.0;
    UObject* cam = FindGalaxyCamera();
    GalaxyStatePacket p{};
    p.active = kGalaxyOn;
    if (cam) {
        // v0.18.115 (the user's request 11 Nov): what the host does there. m_nCurrentState 1 galaxy, 2 cluster, 3 system,
        // 4 planet, 5 planet scan; a system scan pulse lives in m_aSystemScans while it spreads (shown for 3 s after it).
        const int state = Field<int32_t>(cam, GalaxyCam_CurrentState);
        const int pulses = Field<TArray<UObject*>>(cam, GalaxyCam_SystemScans).Count;
        if (state == 3 && pulses > 0) m_systemScanUntilMs = now + 3000.0;
        if (state >= 2) CopyToField(p.cluster, NameOf(Field<UObject*>(cam, GalaxyCam_CurrentCluster)));
        if (state >= 3) CopyToField(p.system, NameOf(Field<UObject*>(cam, GalaxyCam_CurrentSystem)));
        if (state >= 4) CopyToField(p.planet, NameOf(Field<UObject*>(cam, GalaxyCam_CurrentPlanet)));
        if (state == 5) p.active = kGalaxyScanning;
        else if (state == 4) p.active = kGalaxyOrbiting;
        else if (state == 3 && now < m_systemScanUntilMs) p.active = kGalaxyScanning;
        else if (state >= 1 && state <= 3) p.active = kGalaxyFlying;
    }
    const std::string key = std::to_string(p.active) + "|" + SafeString(p.cluster) + "|" + SafeString(p.system) + "|" + SafeString(p.planet);
    if (!m_hostActive || key != m_lastSent)
        Log(std::string("GalaxyView: ") + (net.IsHost() ? "host" : "our") + " galaxy map at " + key + " (" + LineFor(p) + "; game mode " + std::to_string(eb.CurrentGameMode()) +
            (cam ? ", camera state " + std::to_string(Field<int32_t>(cam, GalaxyCam_CurrentState)) : std::string(", no galaxy camera")) + ")");
    m_hostActive = true;
    m_lastSent = key;
    send(p, false);
}


// v0.18.118 (the user's decision 11 Nov ~18:45, galaxy-map control question 4: probe what a scan writes before any build;
// docs/LE3/PROPOSAL_galaxy_map_control_2026-11-11.md). SFXGame.txt: a probe's hit runs SFXGameModeOrbital.EndImpact ->
// SFXPlanetFeature.FeatureProbed (marker + PerformTransition -> BioWorldInfo.ExecuteStateTransition(FeatureTransition, param));
// a landing runs SFXGameModeMultiLand.AttemptLand -> PerformTransition + TriggerEvent('PlanetLanding', map). All of it is
// script-to-script, so the probe polls: the galaxy camera, fuel, credits, the system's Reaper state, the current planet's
// features, and starts plotwatch for the same time.
std::string GalaxyView::WatchLine(UObject* cam, std::string* features) {
    EngineBridge& eb = EngineBridge::Get();
    char b[320];
    UObject* pawn = eb.PC() ? Field<UObject*>(eb.PC(), Controller_Pawn) : nullptr;
    UObject* inv = pawn && eb.IsLiveObject(pawn) ? Field<UObject*>(pawn, Pawn_InvManager) : nullptr;
    const bool sfxInv = inv && eb.IsLiveObject(inv) && eb.IsA(inv, "SFXInventoryManager");
    const float fuel = sfxInv ? Field<float>(inv, InvManager_CurrentFuel) : -1.0f;
    const int credits = sfxInv ? Field<int32_t>(inv, InvManager_Credits) : -1;
    if (!cam) {
        snprintf(b, sizeof(b), "game mode %d, no galaxy camera, fuel %.0f, credits %d", eb.CurrentGameMode(), fuel, credits);
        return b;
    }
    UObject* sys = Field<UObject*>(cam, GalaxyCam_CurrentSystem);
    UObject* planet = Field<UObject*>(cam, GalaxyCam_CurrentPlanet);
    if (sys && (!eb.IsLiveObject(sys) || !eb.IsA(sys, "SFXSystem"))) sys = nullptr;
    if (planet && (!eb.IsLiveObject(planet) || !eb.IsA(planet, "BioPlanet"))) planet = nullptr;
    char sysPart[120] = "";
    if (sys) snprintf(sysPart, sizeof(sysPart), ", system alert %.2f%s, %d scanned", Field<float>(sys, System_ReaperAlertLevel),
                      (Field<uint32_t>(sys, System_Flags150) & System_bReapersChasePlayer) ? ", REAPERS CHASE" : "",
                      Field<int32_t>(sys, System_ScannedPlanets));
    snprintf(b, sizeof(b), "game mode %d, camera state %d, %s | %s | %s, fuel %.0f, credits %d%s, scan pulses %d",
             eb.CurrentGameMode(), Field<int32_t>(cam, GalaxyCam_CurrentState),
             NameOf(Field<UObject*>(cam, GalaxyCam_CurrentCluster)).c_str(), sys ? NameOf(sys).c_str() : "", planet ? NameOf(planet).c_str() : "",
             fuel, credits, sysPart, Field<TArray<UObject*>>(cam, GalaxyCam_SystemScans).Count);
    if (features) *features = planet ? PlanetInfo(planet) : std::string();
    return b;
}

// v0.18.122 (QA 001162: "no SFXPlanetFeature" on Mantun/Tula/Vard; the probe read only Children): a planet's scan state
// (BioPlanet.CanBeSystemScanned / HasBeenSystemScanned) and its features from Children (index = probefeature's n), Features
// and AutoGrantedFeatures (BioPlanet.ObjectVisited probes these once the system scan reached the planet; SFXGame.txt #13297)
std::string GalaxyView::PlanetInfo(UObject* planet) {
    EngineBridge& eb = EngineBridge::Get();
    if (!planet || !eb.IsLiveObject(planet) || !eb.IsA(planet, "BioPlanet")) return {};
    Parms::BoolReturn can{ 0 }, has{ 0 };
    eb.Call(planet, "CanBeSystemScanned", "BioPlanet", &can);
    eb.Call(planet, "HasBeenSystemScanned", "BioPlanet", &has);
    std::string out = std::string(" {system-scannable ") + (can.ReturnValue ? "yes" : "no") + ", scanned " + (has.ReturnValue ? "yes" : "no") + "}";
    std::vector<UObject*> seen;
    auto add = [&](size_t arr, const char* tag) {
        auto& list = Field<TArray<UObject*>>(planet, arr);
        for (int32_t i = 0; list.Data && i < list.Count && i < 40; ++i) {
            UObject* f = list.Data[i];
            if (!f || !eb.IsLiveObject(f) || !eb.IsA(f, "SFXPlanetFeature")) continue;
            if (std::find(seen.begin(), seen.end(), f) != seen.end()) continue;
            seen.push_back(f);
            // v0.18.124 (QA 001185: a war asset's grant left no plot line): SFXGameContent.SFXPlanetFeatureGAWAsset.FeatureProbed
            // unlocks SFXGAWAssetsHandler asset AssetID (BioD_Nor_203aGalaxyMap.txt #121); the SDK lacks the class, so AssetID's
            // offset comes by name and the state from its own IsGAWAssetUnlocked()
            std::string gaw;
            if (eb.IsA(f, "SFXPlanetFeatureGAWAsset")) {
                const int32_t off = eb.PropertyOffset(eb.ClassOf(f), "AssetID");
                Parms::BoolReturn unl{ 0 };
                const bool called = eb.Call(f, "IsGAWAssetUnlocked", "SFXPlanetFeatureGAWAsset", &unl);
                gaw = ", war asset " + (off > 0 ? std::to_string(Field<int32_t>(f, static_cast<size_t>(off))) : std::string("?")) +
                      (called ? (unl.ReturnValue ? " UNLOCKED" : " locked") : " (state unknown)");
            }
            char fb[260];
            snprintf(fb, sizeof(fb), " [%s %d %s type %u, transition %d/%d%s%s%s]", tag, i, eb.NameWithNumber(f).c_str(),
                     static_cast<unsigned>(Field<uint8_t>(f, PlanetFeature_FeatureType)), Field<int32_t>(f, PlanetFeature_FeatureTransition),
                     Field<int32_t>(f, PlanetFeature_TransitionParam),
                     (Field<uint32_t>(f, PlanetFeature_Flags148) & PlanetFeature_bHidden) ? ", hidden" : "",
                     Field<UObject*>(f, PlanetFeature_ParticleComponent) ? ", marker on (probed)" : "", gaw.c_str());
            out += fb;
        }
    };
    add(GalaxyObject_Children, "child");
    add(Planet_Features, "feature");
    add(Planet_AutoGrantedFeatures, "auto");
    return out;
}

void GalaxyView::ProbeWatch(const std::string& args) {
    const double secs = args.empty() ? 300.0 : std::max(5.0, std::min(1200.0, std::atof(args.c_str())));
    m_watchUntilMs = EngineBridge::NowMs() + secs * 1000.0;
    m_watchLast.clear();
    m_watchFeatures.clear();
    m_watchFuel = -1000.0f;
    Log("GalaxyView: galaxywatch for " + std::to_string(static_cast<int>(secs)) + " s (and plotwatch)");
    PlotSync::Get().ProbeWatch(std::to_string(static_cast<int>(secs)));
}

void GalaxyView::WatchTick(double now) {
    if (now < m_watchNextMs) return;
    m_watchNextMs = now + 500.0;
    if (now >= m_watchUntilMs) { m_watchUntilMs = 0; Log("GalaxyView: galaxywatch done"); return; }
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.InGame()) return;
    UObject* cam = FindGalaxyCamera();
    std::string features;
    const std::string line = WatchLine(cam, &features);
    // fuel burns while the ship flies: a change under 5 is left out of the comparison (it shows in the next logged line)
    UObject* pawn = eb.PC() ? Field<UObject*>(eb.PC(), Controller_Pawn) : nullptr;
    UObject* inv = pawn && eb.IsLiveObject(pawn) ? Field<UObject*>(pawn, Pawn_InvManager) : nullptr;
    const float fuel = inv && eb.IsLiveObject(inv) && eb.IsA(inv, "SFXInventoryManager") ? Field<float>(inv, InvManager_CurrentFuel) : -1.0f;
    std::string key = line;
    const size_t f0 = key.find(", fuel "), f1 = key.find(", credits ");
    if (f0 != std::string::npos && f1 != std::string::npos && f1 > f0) key.erase(f0, f1 - f0);
    const bool fuelMoved = std::fabs(fuel - m_watchFuel) >= 5.0f;
    if (key != m_watchLast || fuelMoved) {
        Log("GalaxyView: galaxywatch " + line);
        m_watchLast = key;
        m_watchFuel = fuel;
    }
    if (features != m_watchFeatures) {
        Log("GalaxyView: galaxywatch planet features:" + (features.empty() ? std::string(" none") : features));
        m_watchFeatures = features;
    }
}

// "galaxy features|scan|probe|probefeature <n>": act on the map as its own keys would (the exec functions), or call
// FeatureProbed on one feature of the current planet, as the host would to commit a client's find.
void GalaxyView::ProbeCommand(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    std::istringstream in(args);
    std::string what;
    in >> what;
    UObject* cam = FindGalaxyCamera();
    UObject* pc = eb.PC();
    UObject* mgr = pc && eb.IsA(pc, "BioPlayerController") ? Field<UObject*>(pc, BioPC_GameModeManager2) : nullptr;
    auto modeAt = [&](int i, const char* cls) -> UObject* {
        if (!mgr || !eb.IsLiveObject(mgr)) return nullptr;
        auto& modes = Field<TArray<UObject*>>(mgr, GameModeManager_GameModes);
        UObject* m = modes.Data && modes.Count > i ? modes.Data[i] : nullptr;
        return m && eb.IsLiveObject(m) && eb.IsA(m, cls) ? m : nullptr;
    };
    if (what == "features" || what.empty()) {
        std::string features;
        const std::string line = WatchLine(cam, &features);
        Log("GalaxyView: galaxy " + line + "; features:" + (features.empty() ? std::string(" none") : features));
        return;
    }
    if (what == "scan") {
        UObject* m = modeAt(kGameModeGalaxy, "SFXGameModeGalaxy");
        Parms::NoParms np{};
        const bool ok = m && eb.Call(m, "ScanSystem", "SFXGameModeGalaxy", &np);
        Log(std::string("GalaxyView: galaxy scan: SFXGameModeGalaxy.ScanSystem ") + (ok ? "called" : "not called (no galaxy mode)"));
        return;
    }
    // v0.18.124 (QA 001185: the orbit screen's "Start Scanner" click only highlights it): BioSFHandler_GalaxyMap.Scan
    // (SFXGame.txt #19465: in camera state 4 with m_bPlanetScanable, ExecuteTravel down to the planet scan, state 5)
    if (what == "scanner") {
        UObject* m = modeAt(kGameModeGalaxy, "SFXGameModeGalaxy");
        Parms::ObjectReturn r{ nullptr };
        UObject* gui = nullptr;
        if (m && eb.Call(m, "GetGalaxyMap", "SFXGameModeGalaxy", &r)) gui = static_cast<UObject*>(r.ReturnValue);
        if (!gui || !eb.IsLiveObject(gui) || !eb.IsA(gui, "BioSFHandler_GalaxyMap")) { Log("GalaxyView: galaxy scanner: no galaxy map screen"); return; }
        const int before = cam ? Field<int32_t>(cam, GalaxyCam_CurrentState) : -1;
        Parms::NoParms np{};
        const bool ok = eb.Call(gui, "Scan", "BioSFHandler_GalaxyMap", &np);
        Log("GalaxyView: galaxy scanner: BioSFHandler_GalaxyMap.Scan " + std::string(ok ? "called" : "NOT called") + " (camera state " +
            std::to_string(before) + " -> " + std::to_string(cam ? Field<int32_t>(cam, GalaxyCam_CurrentState) : -1) +
            "; it needs state 4 on a scannable planet; then `galaxy probe` or `galaxy probefeature <n>`)");
        return;
    }
    // v0.18.125 (QA 00:55, research steps R1/R3 of docs/LE3/DESIGN_galaxy_map_2026-11-12.md): the current system's Reaper alert
    // (SFXSystem.m_fReaperAlertLevel, what the scans raise) set by hand, so the chase can start; and the landing site's own
    // land (SFXGameModeMultiLand.AttemptLand, SFXGame.txt: the site's PerformTransition + TriggerEvent('PlanetLanding', map))
    if (what == "alert") {
        float v = -1.0f;
        in >> v;
        UObject* sys = cam ? Field<UObject*>(cam, GalaxyCam_CurrentSystem) : nullptr;
        if (!sys || !eb.IsLiveObject(sys) || !eb.IsA(sys, "SFXSystem") || v < 0.0f) { Log("GalaxyView: galaxy alert <level>: in a system only"); return; }
        const float was = Field<float>(sys, System_ReaperAlertLevel);
        Field<float>(sys, System_ReaperAlertLevel) = v;
        char ab[160];
        snprintf(ab, sizeof(ab), "%s's Reaper alert %.2f -> %.2f (reapers chase %s)", NameOf(sys).c_str(), was, v,
                 (Field<uint32_t>(sys, System_Flags150) & System_bReapersChasePlayer) ? "yes" : "no");
        Log(std::string("GalaxyView: galaxy alert: ") + ab + "; galaxywatch shows what the game does with it");
        return;
    }
    // v0.21.2 (design rule 8, R1: QA 001193, the alert alone started no chase): the game's own chase in the current system:
    // SFXSystem.AddReaperAlertValue up to 100 (ReaperChaseStart: m_bReapersChasePlayer, the music) and BeginReaperGracePeriod (the
    // PlayerController's timer that calls ReaperCaughtPlayer, the game over, after m_fReaperGraceTime). On a client pilot GalaxyHelm
    // swallows that call (its map closes, the host keeps the alert); anywhere else the game over is the game's.
    // v0.21.4 (me3-qa, G5: the watcher's clicks don't reach the map's buttons, and the console is refused in a session): a fuel
    // purchase as the depot's button runs it (BioSFHandler_PCGalaxyMap.BuyFuel: SFXGameModeGalaxy.StartFuel, BuyFuel; SFXGame.txt
    // #28654: 25 fuel for 25 credits a call, in camera state 3 with the depot, m_pDepotObject, selected). The probe selects the depot
    // if it isn't, buys n times (1-40) and logs the fuel and credits; a client pilot's spend reaches the host when it leaves the map.
    // v0.21.5 (me3-qa, 001347: Escape in a system view closes the whole map, and the watcher has no right click): the camera one
    // level up (planet -> system -> cluster -> galaxy), as BioSFHandler_GalaxyMap.ExitPlanet does it (SFXGame.txt #19468:
    // ValidLevelTransition(false), then ZoomCamera(false, true, true)); the zoom takes a moment, so the new state shows in galaxywatch
    if (what == "back") {
        if (!cam || !eb.IsLiveObject(cam)) { Log("GalaxyView: galaxy back: the galaxy map isn't open"); return; }
        const int state = Field<int32_t>(cam, GalaxyCam_CurrentState);
        Parms::ValidLevelTransition v{ 0u, 0u };
        const bool asked = eb.Call(cam, "ValidLevelTransition", "BioCameraBehaviorGalaxy", &v);
        if (!asked || !v.ReturnValue) {
            Log("GalaxyView: galaxy back: no level up from camera state " + std::to_string(state) + (asked ? " (ValidLevelTransition false)" : " (call failed)"));
            return;
        }
        Parms::ZoomCamera z{ 0u, 1u, 1u };
        const bool zoomed = eb.Call(cam, "ZoomCamera", "BioCameraBehaviorGalaxy", &z);
        Log("GalaxyView: galaxy back: camera state " + std::to_string(state) + ", ZoomCamera up " + (zoomed ? "called" : "NOT called") +
            " (the state changes when the zoom ends; `galaxy features` reads it)");
        return;
    }
    if (what == "buyfuel") {
        int n = 1;
        in >> n;
        n = std::max(1, std::min(40, n));
        UObject* m = modeAt(kGameModeGalaxy, "SFXGameModeGalaxy");
        UObject* depot = cam ? Field<UObject*>(cam, GalaxyCam_DepotObject) : nullptr;
        const int state = cam ? Field<int32_t>(cam, GalaxyCam_CurrentState) : -1;
        if (!m || state != 3 || !depot || !eb.IsLiveObject(depot)) {
            Log("GalaxyView: galaxy buyfuel: in a system with a fuel depot only (camera state " + std::to_string(state) + ", depot " +
                (depot ? "yes" : "no") + ")");
            return;
        }
        // v0.21.6 (me3-qa 001359): m_pDepotObject is the map's one depot template, BioA_Nor_203aGalaxyMap InterpActor_22 (tag
        // SystemDepot, mesh Solar_Array), set in every system; the native map shows it only where the system has a depot. So a
        // hidden depot (the actor's bHidden or its mesh's HiddenGame) means none here
        bool hidden = eb.IsA(depot, "Actor") && (Field<uint32_t>(depot, Actor_Flags25C) & Actor_bHidden);
        if (eb.IsA(depot, "DynamicSMActor")) {
            UObject* mesh = Field<UObject*>(depot, DynamicSMActor_StaticMeshComponent);
            if (mesh && eb.IsLiveObject(mesh) && (Field<uint32_t>(mesh, PrimComp_HiddenFlags) & PrimComp_bHidden)) hidden = true;
        }
        if (hidden) {
            Log("GalaxyView: galaxy buyfuel: no fuel depot in this system (the map's depot " + eb.NameWithNumber(depot) + " is hidden here)");
            return;
        }
        std::string sel;
        if (Field<UObject*>(cam, GalaxyCam_SelectedObject) != depot) { Field<UObject*>(cam, GalaxyCam_SelectedObject) = depot; sel = "; the depot selected first"; }
        APawn* me = eb.PlayerPawn();
        UObject* inv = me ? Field<UObject*>(me, Pawn_InvManager) : nullptr;
        if (!inv || !eb.IsLiveObject(inv) || !eb.IsA(inv, "SFXInventoryManager")) { Log("GalaxyView: galaxy buyfuel: no inventory"); return; }
        const float fuel0 = Field<float>(inv, InvManager_CurrentFuel);
        const int32_t cr0 = Field<int32_t>(inv, InvManager_Credits);
        Parms::NoParms np{};
        Parms::BoolReturn can{ 0u };
        const bool asked = eb.Call(m, "CanBuyFuel", "SFXGameModeGalaxy", &can);   // false when the tank is full or credits < 25
        eb.Call(m, "StartFuel", "SFXGameModeGalaxy", &np);
        int calls = 0;
        for (int i = 0; i < n; ++i) if (eb.Call(m, "BuyFuel", "SFXGameModeGalaxy", &np)) ++calls;
        eb.Call(m, "StopFuel", "SFXGameModeGalaxy", &np);
        char fb[200];
        snprintf(fb, sizeof(fb), "%d of %d BuyFuel calls made: fuel %.0f -> %.0f, credits %d -> %d", calls, n, fuel0,
                 Field<float>(inv, InvManager_CurrentFuel), cr0, Field<int32_t>(inv, InvManager_Credits));
        Log(std::string("GalaxyView: galaxy buyfuel at ") + eb.NameWithNumber(depot) + " (shown): " + fb + sel + "; CanBuyFuel " +
            (asked ? (can.ReturnValue ? "true" : "false (tank full or credits under 25)") : "not called"));
        return;
    }
    if (what == "chase") {
        UObject* sys = cam ? Field<UObject*>(cam, GalaxyCam_CurrentSystem) : nullptr;
        if (!sys || !eb.IsLiveObject(sys) || !eb.IsA(sys, "SFXSystem")) { Log("GalaxyView: galaxy chase: in a system only"); return; }
        const float was = Field<float>(sys, System_ReaperAlertLevel);
        Parms::SetReaperAlertLevel add{};
        add.fLevel = was < 100.0f ? 100.0f - was + 1.0f : 1.0f;    // AddReaperAlertValue(float fReaperValue): the same shape
        const bool added = eb.Call(sys, "AddReaperAlertValue", "SFXSystem", &add);
        Parms::NoParms np{};
        const bool grace = eb.Call(sys, "BeginReaperGracePeriod", "SFXSystem", &np);
        char cb[200];
        snprintf(cb, sizeof(cb), "%s: alert %.2f -> %.2f (AddReaperAlertValue %s), reapers chase %s, grace timer %s", NameOf(sys).c_str(), was,
                 Field<float>(sys, System_ReaperAlertLevel), added ? "called" : "NOT called",
                 (Field<uint32_t>(sys, System_Flags150) & System_bReapersChasePlayer) ? "yes" : "no", grace ? "set" : "NOT set");
        Log(std::string("GalaxyView: galaxy chase: ") + cb + "; ReaperCaughtPlayer follows when the timer runs out");
        return;
    }
    // v0.18.130 (QA 001204: the MultiLand reticle follows raw mouse deltas the watcher can't send): "aim" only sets the site, so a
    // real click (the screen's own land input, which GalaxyHelm stops on a pilot) does the rest.
    // v0.21.41 (V2114-3, me3-qa 001542: the click after `galaxy aim` asked nothing: UpdateReticle -> TestLandingCondition clears the
    // site every tick unless the reticle points at it, SFXGame.txt #28815/#28823): "aim [<site name part>]" turns the reticle itself
    // (ReticleRot) at the site's Position, so the game keeps the site under it; "click" then sends the map screen the mouse release
    // a click sends (HandleInputEvent 52, through our ProcessEvent hook: on a pilot GalaxyHelm asks the host, as for a person).
    if (what == "land" || what == "aim" || what == "click") {
        UObject* m = modeAt(kGameModeMultiLand, "SFXGameModeMultiLand");
        std::string want;
        std::getline(in, want);
        while (!want.empty() && want.front() == ' ') want.erase(want.begin());
        auto lowerS = [](std::string s) { for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); return s; };
        if (what == "click") {
            if (!m) { Log("GalaxyView: galaxy click: not on the landing screen (no multi-land mode, game mode " + std::to_string(eb.CurrentGameMode()) + ")"); return; }
            Parms::ObjectReturn r{ nullptr };
            UObject* gui = eb.Call(m, "GetGalaxyMap", "SFXGameModeGalaxy", &r) ? static_cast<UObject*>(r.ReturnValue) : nullptr;
            if (!gui || !eb.IsLiveObject(gui) || !eb.IsA(gui, "BioSFHandler_GalaxyMap")) { Log("GalaxyView: galaxy click: no galaxy map screen"); return; }
            UObject* site = Field<UObject*>(m, MultiLand_LandingSiteFeature);
            Parms::GuiHandleInput hi{};
            hi.nEvent = 52;   // MOUSE_BUTTON_LEFT_RELEASE
            const bool ok = eb.Call(gui, "HandleInputEvent", "SFXGUIMovie", &hi);
            Log("GalaxyView: galaxy click: " + eb.NameWithNumber(gui) + ".HandleInputEvent(52, the mouse release) " + (ok ? "called" : "NOT called") +
                ", the site under the reticle " + (site && eb.IsLiveObject(site) ? eb.NameWithNumber(site) : std::string("none")) +
                " (on a client the host is asked; on the host the game lands)");
            return;
        }
        // the site: the current planet's landing site (FeatureType 5) whose name or LandingSiteMapName holds <want>, else the first
        UObject* site = nullptr;
        std::string listed;
        if (m) {
            UObject* planet = cam ? Field<UObject*>(cam, GalaxyCam_CurrentPlanet) : nullptr;
            const std::string wantL = lowerS(want);
            if (planet && eb.IsLiveObject(planet) && eb.IsA(planet, "BioPlanet"))
                for (size_t arr : { GalaxyObject_Children, Planet_Features }) {
                    auto& list = Field<TArray<UObject*>>(planet, arr);
                    for (int32_t i = 0; list.Data && i < list.Count; ++i) {
                        UObject* f = list.Data[i];
                        if (!f || !eb.IsLiveObject(f) || !eb.IsA(f, "SFXPlanetFeature") || Field<uint8_t>(f, PlanetFeature_FeatureType) != FeatureType_LandingSite) continue;
                        const std::string label = eb.NameWithNumber(f) + "/" + EngineBridge::FStringToUtf8(Field<FStringRaw>(f, PlanetFeature_LandingSiteMapName));
                        if (listed.find(label) == std::string::npos) listed += (listed.empty() ? "" : ", ") + label;
                        if (!site && (wantL.empty() || lowerS(label).find(wantL) != std::string::npos)) site = f;
                    }
                }
        }
        if (m && site) {
            Field<UObject*>(m, MultiLand_LandingSiteFeature) = site;
            const FVector pos = Field<FVector>(site, PlanetFeature_Position);
            const double k = 32768.0 / 3.141592653589793;
            FRotator rot = Field<FRotator>(m, MultiLand_ReticleRot);
            rot.Yaw = static_cast<int32_t>(std::atan2(pos.Y, pos.X) * k);
            rot.Pitch = static_cast<int32_t>(std::atan2(pos.Z, std::sqrt(pos.X * pos.X + pos.Y * pos.Y)) * k);
            rot.Roll = 0;
            Field<FRotator>(m, MultiLand_ReticleRot) = rot;
            const FRotator tl = Field<FRotator>(m, MultiLand_ReticleRotTopLeftClamp), br = Field<FRotator>(m, MultiLand_ReticleRotBottomRightClamp);
            // v0.21.42 (me3-qa 002026: yaw 1343 against clamps 50500..68000, the reticle pinned to the planet's edge, no site):
            // UpdateReticleRotationFromInput clamps the raw int every tick (SFXGame.txt #28817), and the clamp range runs past
            // 65535, so the same direction is written a turn up or down when that puts it inside (1343 -> 66879)
            auto wrapInto = [](int32_t v, int32_t lo, int32_t hi) {
                for (int32_t turn : { 0, 65536, -65536, 131072, -131072 })
                    if (v + turn >= lo && v + turn <= hi) return v + turn;
                return v;
            };
            rot.Yaw = wrapInto(rot.Yaw, br.Yaw, tl.Yaw);
            rot.Pitch = wrapInto(rot.Pitch, br.Pitch, tl.Pitch);
            Field<FRotator>(m, MultiLand_ReticleRot) = rot;
            const bool inClamp = rot.Yaw >= br.Yaw && rot.Yaw <= tl.Yaw && rot.Pitch >= br.Pitch && rot.Pitch <= tl.Pitch;
            // v0.21.46 (automation item 5): the v0.21.42 fix holds: the site's direction lies inside the MultiLand clamp
            COOP_EXPECT_MSG(inClamp, "V2114-3", "galaxy " + what + ": reticle pitch " + std::to_string(rot.Pitch) + " yaw " + std::to_string(rot.Yaw) +
                            " outside the clamps (pitch " + std::to_string(br.Pitch) + ".." + std::to_string(tl.Pitch) + ", yaw " +
                            std::to_string(br.Yaw) + ".." + std::to_string(tl.Yaw) + ")");
            char b2[300];
            snprintf(b2, sizeof(b2), "position (%.1f,%.1f,%.1f), reticle pitch %d yaw %d (clamps pitch %d..%d, yaw %d..%d%s), select distance %.1f",
                     pos.X, pos.Y, pos.Z, rot.Pitch, rot.Yaw, br.Pitch, tl.Pitch, br.Yaw, tl.Yaw, inClamp ? "" : ": OUTSIDE, the game will clamp it",
                     Field<float>(m, MultiLand_SelectDistance));
            Log("GalaxyView: galaxy " + what + ": the reticle turned to the site " + eb.NameWithNumber(site) + ": " + b2);
        } else if (m) Log("GalaxyView: galaxy " + what + ": no landing site " + (want.empty() ? std::string("on this planet") : "'" + want + "'") +
                          " (sites: " + (listed.empty() ? std::string("none") : listed) + ")");
        if (what == "aim") {
            Log(std::string("GalaxyView: galaxy aim: ") + (m ? (site ? "the site stays under the reticle; now `galaxy click` (or a real click / pad A) lands"
                                                                    : "nothing aimed") : "not on the landing screen (no multi-land mode)"));
            return;
        }
        Parms::NoParms np{};
        const bool ok = m && eb.Call(m, "AttemptLand", "SFXGameModeMultiLand", &np);
        Log(std::string("GalaxyView: galaxy land: SFXGameModeMultiLand.AttemptLand ") +
            (ok ? "called (it lands only with a landing site under the reticle)" : "not called (no multi-land mode: orbit a planet with a landing site)"));
        return;
    }
    if (what == "probe") {
        UObject* m = modeAt(kGameModeOrbital, "SFXGameModeOrbital");
        Parms::NoParms np{};
        const bool ok = m && eb.Call(m, "LaunchProbe", "SFXGameModeOrbital", &np);
        Log(std::string("GalaxyView: galaxy probe: SFXGameModeOrbital.LaunchProbe ") + (ok ? "called (at the reticle)" : "not called (no orbital mode)"));
        return;
    }
    if (what == "probefeature") {
        int n = -1;
        in >> n;
        UObject* planet = cam ? Field<UObject*>(cam, GalaxyCam_CurrentPlanet) : nullptr;
        if (!planet || !eb.IsLiveObject(planet) || !eb.IsA(planet, "BioPlanet")) { Log("GalaxyView: galaxy probefeature: no current planet"); return; }
        auto& kids = Field<TArray<UObject*>>(planet, GalaxyObject_Children);
        UObject* f = kids.Data && n >= 0 && n < kids.Count ? kids.Data[n] : nullptr;
        if (!f || !eb.IsLiveObject(f) || !eb.IsA(f, "SFXPlanetFeature")) {
            Log("GalaxyView: galaxy probefeature " + std::to_string(n) + ": no feature there (see galaxy features)");
            return;
        }
        Parms::NoParms np{};
        const bool ok = eb.Call(f, "FeatureProbed", "SFXPlanetFeature", &np);
        Log("GalaxyView: galaxy probefeature " + std::to_string(n) + ": " + eb.NameWithNumber(f) + ".FeatureProbed " + (ok ? "called" : "NOT called") +
            " (transition " + std::to_string(Field<int32_t>(f, PlanetFeature_FeatureTransition)) + "/" +
            std::to_string(Field<int32_t>(f, PlanetFeature_TransitionParam)) + ")");
        return;
    }
    // v0.18.119 (QA's V118 ask, 001141: a click missed Nith because the camera follows the ship): the objects of the map's
    // current level by name. Galaxy view (state 1): the galaxy's clusters; cluster (2): the cluster's systems; system (3) and
    // planet (4): the system's planets and other objects. "goto" puts the ship marker (m_pCrossHairObject, whose location the
    // map saves as the ship's) on the object's actor, "select" then runs the map's own select (BioSFHandler_GalaxyMap.
    // SelectGalaxyItem: enter a system, orbit a planet, use a relay).
    // v0.18.122 (QA 001160/001162: `galaxy scan` pulses but reveals nothing, and the held scan can't be driven): what a pulse
    // does when it reaches a planet, BioPlanet.OnSystemScan(instigator, origin) (SFXGame.txt #13279: OnScanned, the native
    // SetSystemScannedState(true), OnScanned on its children and auto-granted features). Visiting the planet afterwards
    // (orbit) probes its auto-granted features. This is also what a host would run to commit a client's scan.
    if (what == "scanplanet") {
        std::string want;
        std::getline(in, want);
        while (!want.empty() && want.front() == ' ') want.erase(want.begin());
        auto lower = [](std::string s) { for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); return s; };
        const std::string wantL = lower(want);
        UObject* sys = cam ? Field<UObject*>(cam, GalaxyCam_CurrentSystem) : nullptr;
        if (!sys || !eb.IsLiveObject(sys) || !eb.IsA(sys, "SFXSystem") || wantL.empty()) { Log("GalaxyView: galaxy scanplanet <name|all>: in a system only"); return; }
        UObject* shipObj = Field<UObject*>(cam, GalaxyCam_CrossHairObject);
        const FVector origin = shipObj && eb.IsLiveObject(shipObj) && eb.IsA(shipObj, "Actor") ? eb.Location(static_cast<AActor*>(shipObj)) : FVector{};
        auto& kids = Field<TArray<UObject*>>(sys, GalaxyObject_Children);
        int n = 0;
        for (int32_t i = 0; kids.Data && i < kids.Count; ++i) {
            UObject* o = kids.Data[i];
            if (!o || !eb.IsLiveObject(o) || !eb.IsA(o, "BioPlanet")) continue;
            const std::string name = NameOf(o);
            if (wantL != "all" && lower(name).find(wantL) == std::string::npos && lower(eb.Name(o)).find(wantL) == std::string::npos) continue;
            const std::string before = PlanetInfo(o);
            Parms::PlanetOnSystemScan ps{};
            ps.oScanInstigator = cam;
            ps.vScanOrigin = { origin.X, origin.Y, origin.Z };
            const bool ok = eb.Call(o, "OnSystemScan", "BioPlanet", &ps);
            ++n;
            Log("GalaxyView: galaxy scanplanet " + name + ": BioPlanet.OnSystemScan " + (ok ? "called" : "NOT called") + "; before" + before + "; after" + PlanetInfo(o));
        }
        if (!n) Log("GalaxyView: galaxy scanplanet '" + want + "': no planet of that name in " + NameOf(sys));
        return;
    }
    if (what == "list" || what == "goto" || what == "select") {
        if (!cam) { Log("GalaxyView: galaxy " + what + ": no galaxy camera (is the map open?)"); return; }
        const int state = Field<int32_t>(cam, GalaxyCam_CurrentState);
        UObject* parent = state == 1 ? Field<UObject*>(cam, GalaxyCam_GalaxyMap)
                        : state == 2 ? Field<UObject*>(cam, GalaxyCam_CurrentCluster)
                        : Field<UObject*>(cam, GalaxyCam_CurrentSystem);
        if (what == "select") {
            UObject* m = modeAt(kGameModeGalaxy, "SFXGameModeGalaxy");
            Parms::ObjectReturn r{ nullptr };
            UObject* gui = nullptr;
            if (m && eb.Call(m, "GetGalaxyMap", "SFXGameModeGalaxy", &r)) gui = static_cast<UObject*>(r.ReturnValue);
            UObject* sel = Field<UObject*>(cam, GalaxyCam_SelectedObject);
            if (!gui || !eb.IsLiveObject(gui) || !eb.IsA(gui, "BioSFHandler_GalaxyMap")) { Log("GalaxyView: galaxy select: no galaxy map screen"); return; }
            Parms::NoParms np{};
            const bool ok = eb.Call(gui, "SelectGalaxyItem", "BioSFHandler_GalaxyMap", &np);
            Log("GalaxyView: galaxy select: SelectGalaxyItem " + std::string(ok ? "called" : "NOT called") + " (camera state " + std::to_string(state) +
                ", selected " + (sel && eb.IsLiveObject(sel) ? eb.NameWithNumber(sel) : std::string("nothing")) + ")");
            return;
        }
        if (!parent || !eb.IsLiveObject(parent) || !eb.IsA(parent, "SFXGalaxyMapObject")) {
            Log("GalaxyView: galaxy " + what + ": no map object for camera state " + std::to_string(state));
            return;
        }
        std::string want;
        std::getline(in, want);
        while (!want.empty() && want.front() == ' ') want.erase(want.begin());
        auto lower = [](std::string s) { for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); return s; };
        const std::string wantL = lower(want);
        auto& kids = Field<TArray<UObject*>>(parent, GalaxyObject_Children);
        std::string list;
        UObject* hit = nullptr;
        AActor* hitActor = nullptr;
        for (int32_t i = 0; kids.Data && i < kids.Count; ++i) {
            UObject* o = kids.Data[i];
            if (!o || !eb.IsLiveObject(o) || !eb.IsA(o, "SFXGalaxyMapObject") || eb.IsA(o, "SFXPlanetFeature")) continue;
            const std::string name = NameOf(o);
            UObject* a = Field<UObject*>(o, GalaxyObject_ObjectActor);
            bool hasActor = a && eb.IsLiveObject(a) && eb.IsA(a, "Actor");
            std::string via;
            // v0.18.120 (QA 001146: "goto Nith" found nothing, the cluster's systems have no ObjectActor): the map's selectors
            // pair each shown object with its actor.
            // v0.18.121 (QA 001156: the first match was in the system level's selectors, at the system plane Z -39696, while the
            // ship flew the cluster at Z -43850): the selector array of the current level first (1 galaxy, 2 cluster, 3/4 system),
            // else the match nearest the ship's plane; every match is listed with its position.
            if (!hasActor) {
                const size_t arrs[3] = { GalaxyCam_GalaxySelectors, GalaxyCam_ClusterSelectors, GalaxyCam_SystemSelectors };
                const char* arrName[3] = { "galaxy", "cluster", "system" };
                const int mine = state == 1 ? 0 : state == 2 ? 1 : 2;
                UObject* shipNow = Field<UObject*>(cam, GalaxyCam_CrossHairObject);
                const float shipZ = shipNow && eb.IsLiveObject(shipNow) && eb.IsA(shipNow, "Actor") ? eb.Location(static_cast<AActor*>(shipNow)).Z : 0.0f;
                UObject* best = nullptr;
                int bestArr = -1;
                float bestDz = 1e30f;
                std::string cands;
                for (int ai = 0; ai < 3; ++ai) {
                    const auto& sel = Field<TArrayRaw>(cam, arrs[ai]);
                    const uint8_t* base = static_cast<const uint8_t*>(sel.Data);
                    for (int32_t k = 0; base && k < sel.Count && k < 400; ++k) {
                        const uint8_t* e = base + k * GalaxySelector_Stride;
                        UObject* so = *reinterpret_cast<UObject* const*>(e + GalaxySelector_Object);
                        UObject* sa = *reinterpret_cast<UObject* const*>(e + GalaxySelector_Actor);
                        if (so != o || !sa || !eb.IsLiveObject(sa) || !eb.IsA(sa, "Actor")) continue;
                        const FVector sp = eb.Location(static_cast<AActor*>(sa));
                        char cb[120];
                        snprintf(cb, sizeof(cb), " %s:%s@(%.0f,%.0f,%.0f)", arrName[ai], eb.NameWithNumber(sa).c_str(), sp.X, sp.Y, sp.Z);
                        cands += cb;
                        const float dz = std::fabs(sp.Z - shipZ);
                        const bool better = !best || (ai == mine && bestArr != mine) || ((ai == mine) == (bestArr == mine) && dz < bestDz);
                        if (better) { best = sa; bestArr = ai; bestDz = dz; }
                    }
                }
                if (best) { a = best; hasActor = true; via = std::string(", selector actor from ") + arrName[bestArr] + " (candidates" + cands + ")"; }
                // v0.18.123 (QA 001170: "goto Mass Relay" not found, SFXGalaxyMapMassRelay has no actor): the camera holds the
                // system's relay actor itself (m_pMassRelayObject)
                if (!hasActor && eb.IsA(o, "SFXGalaxyMapMassRelay")) {
                    UObject* relay = Field<UObject*>(cam, GalaxyCam_MassRelayObject);
                    if (relay && eb.IsLiveObject(relay) && eb.IsA(relay, "Actor")) { a = relay; hasActor = true; via = ", the camera's relay actor (m_pMassRelayObject)"; }
                }
            }
            list += " [" + name + " (" + eb.Name(eb.ClassOf(o)) + (hasActor ? via : std::string(", no actor")) + ")" +
                    (eb.IsA(o, "BioPlanet") ? PlanetInfo(o) : std::string()) + "]";
            if (!hit && hasActor && !wantL.empty() && (lower(name).find(wantL) != std::string::npos || lower(eb.Name(o)).find(wantL) != std::string::npos)) {
                hit = o;
                hitActor = static_cast<AActor*>(a);
            }
        }
        if (what == "list") {
            Log("GalaxyView: galaxy list (camera state " + std::to_string(state) + ", " + NameOf(parent) + "; selectors system/cluster/galaxy " +
                std::to_string(Field<TArrayRaw>(cam, GalaxyCam_SystemSelectors).Count) + "/" + std::to_string(Field<TArrayRaw>(cam, GalaxyCam_ClusterSelectors).Count) + "/" +
                std::to_string(Field<TArrayRaw>(cam, GalaxyCam_GalaxySelectors).Count) + "):" + list);
            // v0.18.121: the actors the map shows on this level (m_aClusterActors in a cluster, m_aSelectableActors), to find a
            // system's marker if no selector names it
            for (size_t arr : { GalaxyCam_ClusterActors, GalaxyCam_SelectableActors }) {
                const auto& acts = Field<TArray<UObject*>>(cam, arr);
                std::string al;
                for (int32_t k = 0; acts.Data && k < acts.Count && k < 30; ++k) {
                    UObject* x = acts.Data[k];
                    if (!x || !eb.IsLiveObject(x) || !eb.IsA(x, "Actor")) continue;
                    const FVector xp = eb.Location(static_cast<AActor*>(x));
                    char xb[120];
                    snprintf(xb, sizeof(xb), " %s@(%.0f,%.0f,%.0f)", eb.NameWithNumber(x).c_str(), xp.X, xp.Y, xp.Z);
                    al += xb;
                }
                Log(std::string("GalaxyView: galaxy list ") + (arr == GalaxyCam_ClusterActors ? "cluster actors" : "selectable actors") + " (" +
                    std::to_string(acts.Count) + "):" + al);
            }
            return;
        }
        UObject* shipObj = Field<UObject*>(cam, GalaxyCam_CrossHairObject);
        if (!hit) { Log("GalaxyView: galaxy goto '" + want + "': not found here (state " + std::to_string(state) + "):" + list); return; }
        if (!shipObj || !eb.IsLiveObject(shipObj) || !eb.IsA(shipObj, "Actor")) { Log("GalaxyView: galaxy goto: no ship marker"); return; }
        AActor* ship = static_cast<AActor*>(shipObj);
        const FVector from = eb.Location(ship), to = eb.Location(hitActor);
        Parms::SetLocation loc{ { to.X, to.Y, to.Z }, 0, 0 };
        eb.Call(ship, "SetLocation", "Actor", &loc);
        Field<float>(cam, GalaxyCam_ShipMoveSpeed) = 0.0f;
        const FVector got = eb.Location(ship);
        char b[200];
        snprintf(b, sizeof(b), "moved the ship from (%.0f, %.0f, %.0f) to (%.0f, %.0f, %.0f) (target at %.0f, %.0f, %.0f)",
                 from.X, from.Y, from.Z, got.X, got.Y, got.Z, to.X, to.Y, to.Z);
        Log("GalaxyView: galaxy goto " + NameOf(hit) + ": " + b + (loc.ReturnValue ? "" : ", SetLocation refused") +
            "; then `galaxy select` (the selection follows the ship after a moment)");
        return;
    }
    Log("GalaxyView: galaxy features|scan|probe|probefeature <n>|list|goto <name>|select|scanplanet <name|all>|scanner|alert <level>|chase|land|aim");
}

} // namespace ME3Coop
