#include "GalaxyLE2.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "Core/Log.hpp"
#include "EngineBridge.hpp"
#include "GameState.hpp"
#include "Network/NetManager.hpp"
#include "Util/Validation.hpp"
#include "PortGame.hpp"
#include "PortHelm.hpp"
#include "PortHooks.hpp"
#include "PortKismet.hpp"
#include "SdkLayout.hpp"

namespace ME3Coop {
namespace PortGame { std::string GalaxyObjectName(UObject* obj); }   // PortGameLE2.cpp
namespace GalaxyLE2 {

using namespace Sdk;

namespace {
struct Emptied { UObject* planet; int32_t gobj; void* data; int32_t count; };
struct LandEvt { UObject* evt; int32_t gobj; std::vector<uint32_t> flags; int32_t count; };
bool s_registered = false;
bool s_blocked = false;
std::vector<Emptied> s_names;
std::vector<LandEvt> s_events;
std::string s_lastPlanet;          // the planet we last orbited or scanned (GalaxySupport)
int32_t s_lastPlanetRef = 0;
uint8_t s_requestId = 0;
double s_rescanMs = 0;
double s_lastAskMs = -1e12;        // v0.19.157: one request per 3 s (the Land press and the event may both come)
bool s_inOrbit = false;            // v0.19.157: for the hint on entering an orbit
int s_inputLogs = 0;
// v0.21.333 (D18; the user, 30 Dec: the ship lands by itself once the host has accepted, as in ME1 and ME3)
bool s_askNext = false;            // client: our confirm key; asked on the next tick, once the game has worked out the planet's number
std::string s_askHow;
double s_closeSinceMs = 0, s_closeNextMs = 0;   // client: the host accepted, our map closes
int s_closeTries = 0;
struct HostLand {
    bool on = false, fired = false;
    uint8_t slot = 0, requestId = 0;
    std::string planet, map;
    int32_t world = 0;
    uint64_t epoch = 0;
    double sinceMs = 0, idleMs = 0, firedMs = 0;
    int modeAtFire = 0;
    bool modeChanged = false;
} s_land;

// v0.19.159 (the user 11 Nov ~18:45: a client's scans, probes and purchases count for the party via the host; QA 001216: a launch
// spends resource 8 at once, the impact ~3.6 s later adds that mineral, AdjustResource on the local pawn's SFXInventoryManager).
// A client pilot's own counts are watched while its map is open; each change goes to the host, which applies it to its own counts
// (the party's) and answers with its new count, which the client then takes. Resources (EInventoryResourceTypes, SDK LE2):
// 0 credits, 4-7 eezo/iridium/palladium/platinum, 8 probes, 9 fuel.
constexpr int kRes[] = { 0, 4, 5, 6, 7, 8, 9 };
constexpr int kResCount = 7;
const char* ResName(int r) {
    switch (r) { case 0: return "credits"; case 4: return "eezo"; case 5: return "iridium"; case 6: return "palladium";
                 case 7: return "platinum"; case 8: return "probes"; case 9: return "fuel"; default: return "?"; }
}
int ResIndex(int r) { for (int i = 0; i < kResCount; ++i) if (kRes[i] == r) return i; return -1; }
bool s_resKnown = false;
int32_t s_res[kResCount] = {};
// v0.21.71 (me2-qa 002294, B3: a client's depot purchase stayed local; the party paid nothing): the depot's fuel is
// SFXInventoryManager.CurrentFuel (SFXGameModeGalaxy.BuyFuel, SFXGame.txt #24942), not resource 9, which stays 0. The watch keeps it too.
float s_fuel = 0.0f;
double s_resNextMs = 0;
struct ResAsk { uint8_t id; int res; };   // our open requests (the answer doesn't name the kind)
std::vector<ResAsk> s_resAsks;

UObject* Inventory() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    UObject* pawn = pc ? Field<UObject*>(pc, Controller_Pawn) : nullptr;
    UObject* inv = pawn && eb.IsLiveObject(pawn) ? Field<UObject*>(pawn, Pawn_InvManager) : nullptr;
    return inv && eb.IsLiveObject(inv) && eb.IsA(inv, "SFXInventoryManager") ? inv : nullptr;
}
bool GetRes(UObject* inv, int r, int32_t& out) {
    Parms::GetResource p{};
    p.eInvResType = static_cast<uint8_t>(r);
    if (!EngineBridge::Get().Call(inv, "GetResource", "SFXInventoryManager", &p)) return false;
    out = p.ReturnValue;
    return true;
}
bool AdjustRes(UObject* inv, int r, int32_t amount, bool notify) {
    Parms::AdjustResource p{};
    p.eInvResType = static_cast<uint8_t>(r);
    p.Amount = amount;
    p.bShowNotification = notify ? 1 : 0;
    return EngineBridge::Get().Call(inv, "AdjustResource", "SFXInventoryManager", &p);
}
bool ReadAll(int32_t (&v)[kResCount]) {
    UObject* inv = Inventory();
    if (!inv) return false;
    for (int i = 0; i < kResCount; ++i) if (!GetRes(inv, kRes[i], v[i])) return false;
    return true;
}
void SendRes(GalaxyActionOp op, int r, int32_t amount, int32_t credits) {
    GalaxyActionPacket p{};
    p.op = op;
    p.requestId = ++s_requestId;
    p.a = r;
    p.b = amount;
    p.c = op == GalaxyActionOp::Buy ? credits : s_lastPlanetRef;
    CopyToField(p.path, s_lastPlanet);
    NetManager::Get().SendToHost(CH_WORLD, p, true);
    if (s_resAsks.size() > 32) s_resAsks.erase(s_resAsks.begin());
    s_resAsks.push_back({ p.requestId, r });
    Log(std::string("GalaxyLE2: sent the host our ") + (op == GalaxyActionOp::Buy ? "purchase: " : "") + std::to_string(amount) + " " +
        ResName(r) + (op == GalaxyActionOp::Buy ? " for " + std::to_string(credits) + " credits" : std::string(" (") + (s_lastPlanet.empty() ? "?" : s_lastPlanet) + ")"));
}

// client pilot, map open: our counts against the last ones; changes go to the host
void WatchResources(double now) {
    if (now < s_resNextMs) return;
    s_resNextMs = now + 500.0;
    int32_t v[kResCount];
    if (!ReadAll(v)) return;
    UObject* fuelInv = Inventory();
    const float fuel = fuelInv ? Field<float>(fuelInv, SFXInventoryManager_CurrentFuel) : s_fuel;
    if (!s_resKnown) {
        memcpy(s_res, v, sizeof(s_res));
        s_fuel = fuel;
        s_resKnown = true;
        std::string line;
        for (int i = 0; i < kResCount; ++i) line += std::string(i ? ", " : "") + ResName(kRes[i]) + " " + std::to_string(v[i]);
        Log("GalaxyLE2: our counts at the helm: " + line);
        return;
    }
    int32_t d[kResCount];
    bool any = false;
    for (int i = 0; i < kResCount; ++i) { d[i] = v[i] - s_res[i]; any = any || d[i]; }
    const int32_t dFuel = static_cast<int32_t>(fuel - s_fuel + (fuel >= s_fuel ? 0.5f : -0.5f));   // v0.21.71: CurrentFuel, whole units
    if (!any && !dFuel) return;
    memcpy(s_res, v, sizeof(s_res));
    if (dFuel) s_fuel = fuel;
    const int iC = ResIndex(0), iP = ResIndex(8), iF = ResIndex(9);
    int32_t spent = d[iC] < 0 ? -d[iC] : 0;   // a depot purchase: credits down, fuel or probes up
    // v0.21.71: the depot's fuel (CurrentFuel) rose: a purchase at 1 credit a unit (BuyFuel: +25 fuel, -25 credits; #24942). Priced
    // from the fuel, not our credits: a held button buys every 0.1 s and StoreCredits puts our credits back after each drop, so the
    // credit change across one 0.5 s watch can be nothing.
    if (dFuel > 0 && d[iF] <= 0) {
        SendRes(GalaxyActionOp::Buy, 9, dFuel, dFuel);
        spent = 0;
        if (d[iC] < 0) d[iC] = 0;
    }
    if (dFuel < 0) Log("GalaxyLE2: our flight used " + std::to_string(-dFuel) + " fuel (CurrentFuel, our own map); not sent");
    for (int i : { iP, iF }) {
        if (d[i] > 0 && spent > 0) {
            const int32_t share = (i == iP && d[iF] > 0) ? 0 : spent;   // both bought at once: the credits go with the fuel
            SendRes(GalaxyActionOp::Buy, kRes[i], d[i], share);
            if (share) spent = 0;
            d[i] = 0;
        }
    }
    if (d[iC] && spent) Log("GalaxyLE2: our credits changed by " + std::to_string(d[iC]) + " with nothing bought here (a purchase of the party's, or the host's number set); not sent");
    else if (d[iC] > 0) Log("GalaxyLE2: our credits rose by " + std::to_string(d[iC]) + "; not sent");
    if (d[iF] < 0) Log("GalaxyLE2: our flight used " + std::to_string(-d[iF]) + " fuel (our own map); not sent");
    for (int i = 1; i < kResCount; ++i) {   // minerals found, probes launched
        if (kRes[i] == 9 || !d[i]) continue;
        if (kRes[i] == 8 && d[i] > 0) { Log("GalaxyLE2: our probes rose by " + std::to_string(d[i]) + " with no credits spent; not sent"); continue; }
        // v0.21.127 (me2-qa 003056, the 15 Dec session's out-of-fuel note): at the helm only the game's out-of-fuel penalty takes minerals
        // (BioCameraBehaviorGalaxy.OutOfFuelPenalty, SFXGame.txt #3338: Rand(distance * 10) + 500 of one mineral, AdjustResource on our own
        // pawn's inventory), and it stayed on our copy ('differs res.iridium' to the end). The party's minerals are the host's: sent as a loss.
        if (kRes[i] != 8 && d[i] < 0) {
            Log("GalaxyLE2: our " + std::string(ResName(kRes[i])) + " fell by " + std::to_string(-d[i]) + " (the out-of-fuel penalty); sent to the host");
            SendRes(GalaxyActionOp::Resource, kRes[i], d[i], 0);
            continue;
        }
        SendRes(GalaxyActionOp::Resource, kRes[i], d[i], 0);
    }
}

// v0.19.176 (the planet a client probed stayed full on the host's map): our scanner's hits on the host's planet too. On a probe's
// impact SFXGameModeOrbital.EndImpact (dump SFXGame.txt) takes each feature's ScaledAmount down and saves the impact through
// BioPlanet.SaveProbeImpact(SphereToPlanePos(pos, 100)), pos = (ProbeTargetLocation - Planet.Location) / 5.5 << Planet.Rotation.
// The client pilot watches its scanner: each feature's lower amount goes as GalaxyAction Deplete, each impact's pos (ImpactActive
// 1 -> 0, EndImpact's own frame) as ProbeHit. The host saves the impact on its BioPlanet (same path) and, if its planet is already
// set up this session (bInitialized; else LoadPlanetData replays the saved impacts), takes the features down too.
UObject* s_scanPlanet = nullptr;
std::string s_scanPath;
std::vector<int32_t> s_scanAmounts;
bool s_impactWas = false;
uint64_t s_scanEpoch = 0;

UObject* ScannerGameData(UObject*& om) {
    EngineBridge& eb = EngineBridge::Get();
    om = PortGame::GameModeObject(10);
    if (!om || !eb.IsLiveObject(om) || !eb.IsA(om, "SFXGameModeOrbital")) return nullptr;
    Parms::OrbitalGetGameData g{};
    if (!eb.Call(om, "GetGameData", "SFXGameModeOrbital", &g)) return nullptr;
    UObject* gd = static_cast<UObject*>(g.ReturnValue);
    return gd && eb.IsLiveObject(gd) && eb.IsA(gd, "BioSeqAct_OrbitalGame") ? gd : nullptr;
}
bool FeatureAmounts(UObject* planet, std::vector<int32_t>& out) {
    EngineBridge& eb = EngineBridge::Get();
    out.clear();
    const TArrayRaw& fa = Field<TArrayRaw>(planet, BioPlanet_Features);
    if (fa.Count < 0 || fa.Count > 1024 || (fa.Count && !fa.Data)) return false;   // v0.19.178: 64 refused a real planet (QA 001286)
    UObject** f = static_cast<UObject**>(fa.Data);
    for (int32_t i = 0; i < fa.Count; ++i) {
        if (!f[i] || !eb.IsLiveObject(f[i])) { out.push_back(-1); continue; }
        out.push_back(Field<int32_t>(f[i], PlanetFeature_ScaledAmount));
    }
    return true;
}
// v << R (UE3's unrotate: the vector in R's frame), FRotationMatrix's axes
FVector Unrotate(const FVector& v, const FRotator& r) {
    const double k = 6.283185307179586 / 65536.0;
    const double sp = std::sin(r.Pitch * k), cp = std::cos(r.Pitch * k), sy = std::sin(r.Yaw * k), cy = std::cos(r.Yaw * k),
                 sr = std::sin(r.Roll * k), cr = std::cos(r.Roll * k);
    const double x[3] = { cp * cy, cp * sy, sp };
    const double y[3] = { sr * sp * cy - cr * sy, sr * sp * sy + cr * cy, -sr * cp };
    const double z[3] = { -(cr * sp * cy + sr * sy), cy * sr - cr * sp * sy, cr * cp };
    return FVector(static_cast<float>(v.X * x[0] + v.Y * x[1] + v.Z * x[2]), static_cast<float>(v.X * y[0] + v.Y * y[1] + v.Z * y[2]),
                   static_cast<float>(v.X * z[0] + v.Y * z[1] + v.Z * z[2]));
}
int32_t FloatBits(float f) { int32_t i; std::memcpy(&i, &f, 4); return i; }
float BitsFloat(int32_t i) { float f; std::memcpy(&f, &i, 4); return f; }

void SendPlanetOp(GalaxyActionOp op, int32_t a, int32_t b, int32_t c) {
    GalaxyActionPacket p{};
    p.op = op;
    p.requestId = ++s_requestId;
    p.a = a; p.b = b; p.c = c;
    CopyToField(p.path, s_scanPath);
    NetManager::Get().SendToHost(CH_WORLD, p, true);
}

// client pilot, the scanner (game mode 10), every tick
void WatchScanner() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* om = nullptr;
    UObject* gd = ScannerGameData(om);
    // v0.19.177 (QA 001279: BioSeqAct_OrbitalGame.CurrentPlanet had 0 features while the galaxy camera's planet had 15): the
    // camera's planet (as the probe `galaxy watch` reads it), the game data's only as a fallback
    UObject* planet = nullptr;
    if (UObject* gm = PortGame::GameModeObject(9); gm && eb.IsLiveObject(gm) && eb.IsA(gm, "SFXGameModeGalaxy"))
        if (UObject* cam = Field<UObject*>(gm, GameModeGalaxy_GalaxyCam); cam && eb.IsLiveObject(cam) && eb.IsA(cam, "BioCameraBehaviorGalaxy"))
            planet = Field<UObject*>(cam, GalaxyCam_CurrentPlanet);
    if (!planet || !eb.IsLiveObject(planet) || !eb.IsA(planet, "BioPlanet")) planet = gd ? Field<UObject*>(gd, OrbitalGame_CurrentPlanet) : nullptr;
    if (!gd || !planet || !eb.IsLiveObject(planet) || !eb.IsA(planet, "BioPlanet")) { s_scanPlanet = nullptr; s_impactWas = false; return; }
    if (planet != s_scanPlanet || s_scanEpoch != eb.WorldEpoch()) {
        s_scanPlanet = planet;
        s_scanEpoch = eb.WorldEpoch();
        s_scanPath = eb.FullPath(planet, 12);
        FeatureAmounts(planet, s_scanAmounts);
        s_impactWas = (Field<uint32_t>(om, Orbital_Flags2E0) & Orbital_bImpactActive) != 0;
        Log("GalaxyLE2: scanning " + s_scanPath + " (" + std::to_string(s_scanAmounts.size()) + " features)");
        return;
    }
    const bool impact = (Field<uint32_t>(om, Orbital_Flags2E0) & Orbital_bImpactActive) != 0;
    if (s_impactWas && !impact) {   // EndImpact ran: its pos, as it computed it
        UObject* pact = Field<UObject*>(gd, OrbitalGame_Planet);
        if (pact && eb.IsLiveObject(pact)) {
            const FVector t = Field<FVector>(om, Orbital_ProbeTargetLocation);
            const FVector l = eb.Location(pact);
            const FVector pos = Unrotate((t - l) * (1.0f / 5.5f), eb.Rotation(pact));
            SendPlanetOp(GalaxyActionOp::ProbeHit, FloatBits(pos.X), FloatBits(pos.Y), FloatBits(pos.Z));
            char buf[96];
            std::snprintf(buf, sizeof buf, " (%.1f %.1f %.1f)", pos.X, pos.Y, pos.Z);
            Log("GalaxyLE2: our probe hit " + s_scanPath + buf + ": sent to the host");
        }
    }
    s_impactWas = impact;
    std::vector<int32_t> now;
    const bool read = FeatureAmounts(planet, now);
    if (!read || now.size() != s_scanAmounts.size()) {
        static size_t s_loggedCount = SIZE_MAX;
        if (now.size() != s_loggedCount) { s_loggedCount = now.size(); Log("GalaxyLE2: " + s_scanPath + " now has " + std::to_string(now.size()) + " features" + (read ? "" : " (unreadable)")); }
        s_scanAmounts = now;
        return;
    }
    for (size_t i = 0; i < now.size(); ++i) {
        if (now[i] >= 0 && s_scanAmounts[i] >= 0 && now[i] < s_scanAmounts[i]) {
            SendPlanetOp(GalaxyActionOp::Deplete, static_cast<int32_t>(i), now[i], static_cast<int32_t>(now.size()));
            Log("GalaxyLE2: feature " + std::to_string(i) + " of " + s_scanPath + " " + std::to_string(s_scanAmounts[i]) + " -> " + std::to_string(now[i]) + ": sent to the host");
        }
    }
    s_scanAmounts = now;
}

// v0.19.177 (QA 001279: the host's planet, set up after the client's hits, stayed full): a client's lower amounts for a planet not
// set up here wait, and are applied once our map sets it up (HostPendingTick)
std::map<std::string, std::vector<int32_t>> s_pendingFeat;
double s_pendingNextMs = 0;
// v0.19.178 (QA 001286: the host's later scan of the probed planet showed it full and no marker though the hits were saved on the
// object found by the pilot's path): the planet the host's own camera shows, once per planet: path, features, set up, saved hits
UObject* s_hostScanLogged = nullptr;
// v0.19.180 (QA 001292: the amounts arrived, but the host's map showed "saved hits 0" and no marker; SaveProbeImpact's store was
// gone by the time the map set the planet up): a pilot's hits wait too, and once our map shows that planet (its game data and
// planet actor there) each goes through SFXGameModeOrbital.ShowProbeImpactVFX, the game's own marker and save (SFXGame.txt #25168)
std::map<std::string, std::vector<FVector>> s_pendingHits;
void HostReplayHits() {
    if (s_pendingHits.empty()) return;
    EngineBridge& eb = EngineBridge::Get();
    const int mode = eb.CurrentGameMode();
    if (mode != 9 && mode != 10) return;
    UObject* gm = PortGame::GameModeObject(9);
    UObject* cam = (gm && eb.IsLiveObject(gm) && eb.IsA(gm, "SFXGameModeGalaxy")) ? Field<UObject*>(gm, GameModeGalaxy_GalaxyCam) : nullptr;
    UObject* planet = (cam && eb.IsLiveObject(cam) && eb.IsA(cam, "BioCameraBehaviorGalaxy")) ? Field<UObject*>(cam, GalaxyCam_CurrentPlanet) : nullptr;
    if (!planet || !eb.IsLiveObject(planet) || !eb.IsA(planet, "BioPlanet") || !(Field<uint32_t>(planet, BioPlanet_Flags1A8) & BioPlanet_bInitialized)) return;
    auto it = s_pendingHits.find(eb.FullPath(planet, 12));
    if (it == s_pendingHits.end()) return;
    UObject* om = nullptr;
    UObject* gd = ScannerGameData(om);
    UObject* pact = gd ? Field<UObject*>(gd, OrbitalGame_Planet) : nullptr;
    if (!om || !pact || !eb.IsLiveObject(pact)) return;   // not yet: the next tick
    Parms::LoadProbeImpacts before{}, after{};
    eb.Call(planet, "LoadProbeImpacts", "BioPlanet", &before);
    int shown = 0;
    for (const FVector& v : it->second) {
        uint8_t parms[0x40] = {};   // USFXGameModeOrbital_execShowProbeImpactVFX_Parms: PlanetData 0x00, pos 0x08, Planet 0x14 (packed)
        std::memcpy(parms + 0x00, &planet, sizeof(planet));
        const float pos[3] = { v.X, v.Y, v.Z };
        std::memcpy(parms + 0x08, pos, sizeof(pos));
        std::memcpy(parms + 0x14, &pact, sizeof(pact));
        if (eb.Call(om, "ShowProbeImpactVFX", "SFXGameModeOrbital", parms)) ++shown;
    }
    eb.Call(planet, "LoadProbeImpacts", "BioPlanet", &after);
    Log("GalaxyLE2: the pilot's " + std::to_string(it->second.size()) + " probe hit(s) on " + eb.NameWithNumber(planet) + " shown on our map: " +
        std::to_string(shown) + " (saved hits " + std::to_string(before.vImpacts.Count) + " -> " + std::to_string(after.vImpacts.Count) + ")");
    s_pendingHits.erase(it);
}
void HostScanLog() {
    EngineBridge& eb = EngineBridge::Get();
    const int mode = eb.CurrentGameMode();
    if (mode != 9 && mode != 10) { s_hostScanLogged = nullptr; return; }
    UObject* gm = PortGame::GameModeObject(9);
    UObject* cam = (gm && eb.IsLiveObject(gm) && eb.IsA(gm, "SFXGameModeGalaxy")) ? Field<UObject*>(gm, GameModeGalaxy_GalaxyCam) : nullptr;
    UObject* planet = (cam && eb.IsLiveObject(cam) && eb.IsA(cam, "BioCameraBehaviorGalaxy")) ? Field<UObject*>(cam, GalaxyCam_CurrentPlanet) : nullptr;
    if (!planet || !eb.IsLiveObject(planet) || !eb.IsA(planet, "BioPlanet") || planet == s_hostScanLogged) return;
    if (mode != 10 && !(Field<uint32_t>(planet, BioPlanet_Flags1A8) & BioPlanet_bInitialized)) return;   // log once it is set up, or in the scanner
    s_hostScanLogged = planet;
    std::vector<int32_t> amounts;
    FeatureAmounts(planet, amounts);
    Parms::LoadProbeImpacts hits{};
    eb.Call(planet, "LoadProbeImpacts", "BioPlanet", &hits);
    const std::string path = eb.FullPath(planet, 12);
    Log("GalaxyLE2: our map shows " + path + " (" + std::to_string(amounts.size()) + " features, set up " +
        ((Field<uint32_t>(planet, BioPlanet_Flags1A8) & BioPlanet_bInitialized) ? "yes" : "no") + ", saved hits " + std::to_string(hits.vImpacts.Count) +
        (s_pendingFeat.count(path) ? ", a pilot's amounts waiting for it" : "") + ")");
}
void HostPendingTick(double now) {
    HostScanLog();
    HostReplayHits();   // v0.19.180
    if (s_pendingFeat.empty() || now < s_pendingNextMs) return;   // (HostScanLog above runs every tick)
    s_pendingNextMs = now + 1000.0;
    EngineBridge& eb = EngineBridge::Get();
    for (auto it = s_pendingFeat.begin(); it != s_pendingFeat.end();) {
        UObject* planet = eb.FindObjectByPath(it->first, "BioPlanet");
        if (!planet || !eb.IsLiveObject(planet) || !(Field<uint32_t>(planet, BioPlanet_Flags1A8) & BioPlanet_bInitialized)) { ++it; continue; }
        std::vector<int32_t> amounts;
        const TArrayRaw& fa = Field<TArrayRaw>(planet, BioPlanet_Features);
        if (!FeatureAmounts(planet, amounts) || amounts.size() != it->second.size()) {
            Log("GalaxyLE2: the probed " + eb.NameWithNumber(planet) + " is set up here with " + std::to_string(amounts.size()) + " features, the pilot's had " +
                std::to_string(it->second.size()) + "; not applied");
            it = s_pendingFeat.erase(it);
            continue;
        }
        int applied = 0;
        for (size_t i = 0; i < amounts.size(); ++i) {
            UObject* f = static_cast<UObject**>(fa.Data)[i];
            if (it->second[i] < 0 || !f || !eb.IsLiveObject(f)) continue;
            int32_t& amt = Field<int32_t>(f, PlanetFeature_ScaledAmount);
            if (it->second[i] < amt) { amt = it->second[i]; ++applied; }
        }
        Log("GalaxyLE2: the probed " + eb.NameWithNumber(planet) + " is set up here: " + std::to_string(applied) + " feature(s) taken down as the pilot's");
        it = s_pendingFeat.erase(it);
    }
}

// host: a client pilot's probe hit or a feature it took down, on our copy of that planet
void HostPlanet(uint8_t slot, const GalaxyActionPacket& p) {
    EngineBridge& eb = EngineBridge::Get();
    const std::string who = "Player " + std::to_string(slot + 1);
    const std::string path = SafeString(p.path);
    const char* what = p.op == GalaxyActionOp::ProbeHit ? "probe hit" : "feature change";
    if (PortHelm::Get().Pilot() != slot) { Log("GalaxyLE2: " + who + "'s " + what + " at " + path + ": refused (no helm)"); return; }
    UObject* planet = path.empty() ? nullptr : eb.FindObjectByPath(path, "BioPlanet");
    if (!planet || !eb.IsLiveObject(planet)) { Log("GalaxyLE2: " + who + "'s " + what + ": no planet " + path + " here"); return; }
    const bool setUp = (Field<uint32_t>(planet, BioPlanet_Flags1A8) & BioPlanet_bInitialized) != 0;
    if (p.op == GalaxyActionOp::ProbeHit) {
        const FVector v(BitsFloat(p.a), BitsFloat(p.b), BitsFloat(p.c));
        if (!std::isfinite(v.X) || !std::isfinite(v.Y) || !std::isfinite(v.Z) || v.Size() > 1000.0f) { Log("GalaxyLE2: " + who + "'s probe hit: bad position; refused"); return; }
        Parms::SphereToPlanePos s{};
        s.vSphere = { v.X, v.Y, v.Z };
        s.SphereRadius = 100.0f;
        const bool conv = eb.Call(planet, "SphereToPlanePos", "BioPlanet", &s);
        Parms::SaveProbeImpact si{};
        si.vImpact = s.ReturnValue;
        if (!setUp) { std::vector<FVector>& ph = s_pendingHits[path]; if (ph.size() < 64) ph.push_back(v); }   // v0.19.180: shown once set up
        Parms::LoadProbeImpacts before{}, after{};
        eb.Call(planet, "LoadProbeImpacts", "BioPlanet", &before);   // a few bytes per hit stay with the engine's allocator
        const bool saved = conv && eb.Call(planet, "SaveProbeImpact", "BioPlanet", &si);
        eb.Call(planet, "LoadProbeImpacts", "BioPlanet", &after);
        char buf[128];
        std::snprintf(buf, sizeof buf, " (%.1f %.1f %.1f -> plane %.3f %.3f)", v.X, v.Y, v.Z, s.ReturnValue.X, s.ReturnValue.Y);
        Log("GalaxyLE2: " + who + "'s probe hit on " + eb.NameWithNumber(planet) + buf + ": " + (saved ? "saved here" : "NOT saved") +
            " (its saved hits " + std::to_string(before.vImpacts.Count) + " -> " + std::to_string(after.vImpacts.Count) + ")" +
            (setUp ? "" : " (not set up here yet: its features follow the saved hits when the map loads it)"));
        return;
    }
    if (!setUp) {
        if (p.c <= 0 || p.c > 1024 || p.a < 0 || p.a >= p.c || p.b < 0) return;
        std::vector<int32_t>& pend = s_pendingFeat[path];
        if (static_cast<int32_t>(pend.size()) != p.c) pend.assign(static_cast<size_t>(p.c), -1);
        if (pend[p.a] < 0 || p.b < pend[p.a]) pend[p.a] = p.b;
        Log("GalaxyLE2: " + who + "'s probe took feature " + std::to_string(p.a) + " of " + eb.NameWithNumber(planet) + " to " + std::to_string(p.b) +
            ": not set up here yet; applied once it is");
        return;
    }
    std::vector<int32_t> amounts;
    if (!FeatureAmounts(planet, amounts) || static_cast<int32_t>(amounts.size()) != p.c || p.a < 0 || p.a >= p.c || p.b < 0) {
        Log("GalaxyLE2: " + who + "'s feature change on " + eb.NameWithNumber(planet) + ": features don't match (" + std::to_string(amounts.size()) + " here, " + std::to_string(p.c) + " there)");
        return;
    }
    UObject* f = static_cast<UObject**>(Field<TArrayRaw>(planet, BioPlanet_Features).Data)[p.a];
    if (!f || !eb.IsLiveObject(f)) return;
    int32_t& amt = Field<int32_t>(f, PlanetFeature_ScaledAmount);
    const int32_t before = amt;
    if (p.b < amt) amt = p.b;
    Log("GalaxyLE2: " + who + "'s probe took feature " + std::to_string(p.a) + " of " + eb.NameWithNumber(planet) + " " + std::to_string(before) + " -> " + std::to_string(amt));
}

std::string LowerPath(UObject* o) {
    std::string s = EngineBridge::Get().FullPath(o, 12);
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}
// client: the planet we orbit: its path's hash and its number, as the game's own landing works it out
void OurPlanet(uint32_t& hash, int32_t& world) {
    EngineBridge& eb = EngineBridge::Get();
    hash = 0;
    world = 0;
    UObject* gm = PortGame::GameModeObject(9);
    UObject* cam = gm && eb.IsLiveObject(gm) && eb.IsA(gm, "SFXGameModeGalaxy") ? Field<UObject*>(gm, GameModeGalaxy_GalaxyCam) : nullptr;
    if (!cam || !eb.IsLiveObject(cam) || !eb.IsA(cam, "BioCameraBehaviorGalaxy")) return;
    UObject* planet = Field<UObject*>(cam, GalaxyCam_CurrentPlanet);
    if (!planet || !eb.IsLiveObject(planet) || !eb.IsA(planet, "BioPlanet")) return;
    hash = Fnv1a32(LowerPath(planet).c_str());
    int32_t plot = 0;
    if (UObject* table = PortGame::PlotTable()) {
        Parms::PlotGetIntByName g{};
        if (eb.FindName("Active_World", g.nmLabel) && eb.Call(table, "GetIntByName", "BioGlobalVariableTable", &g)) plot = g.ReturnValue;
    }
    const int32_t camWorld = Field<int32_t>(cam, GalaxyCam_ActiveWorld), own = Field<int32_t>(planet, BioPlanet_ActiveWorld);
    world = camWorld > 0 ? camWorld : own > 0 ? own : plot;
    Log("GalaxyLE2: we orbit " + eb.FullPath(planet, 12) + ", its number " + std::to_string(world) + " (map " + std::to_string(camWorld) + ", planet " +
        std::to_string(own) + ", Active_World " + std::to_string(plot) + ")");
}

void AskHostToLand(const char* how) {
    const double now = EngineBridge::NowMs();
    if (now - s_lastAskMs < 3000.0) return;
    s_lastAskMs = now;
    GalaxyActionPacket p{};
    p.op = GalaxyActionOp::Land;
    p.requestId = ++s_requestId;
    OurPlanet(p.pathHash, p.c);   // v0.21.333: the host lands there by itself
    CopyToField(p.path, s_lastPlanet);
    NetManager::Get().SendToHost(CH_WORLD, p, true);
    const std::string where = s_lastPlanet.empty() ? std::string("this planet") : s_lastPlanet;
    GameState::Get().SetStatus("Asked the host to land at " + where + "...");
    Log("GalaxyLE2: our landing at " + where + " stopped here (" + how + "); asked the host");
}

void Status(const std::string& s) { GameState::Get().SetStatus(s); }

// every planet's map name emptied / back (QA 001187: an empty MapName loads nothing on a Land)
void BlockNames(bool on) {
    EngineBridge& eb = EngineBridge::Get();
    if (!on) {
        int back = 0;
        for (const auto& e : s_names) {
            if (!eb.IsLiveAt(e.planet, e.gobj)) continue;
            FStringRaw& s = Field<FStringRaw>(e.planet, BioPlanet_MapName);
            if (s.Data == e.data && s.Count == 0) { s.Count = e.count; ++back; }
        }
        if (!s_names.empty()) Log("GalaxyLE2: " + std::to_string(back) + " planet map name(s) back");
        s_names.clear();
        return;
    }
    TArray<UObject*>* objs = eb.GObjects();
    UClass* cls = eb.FindClass("BioPlanet");
    int added = 0;
    for (int32_t i = 0; cls && objs && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !eb.IsA(o, cls) || eb.IsPendingKill(o)) continue;
        FStringRaw& s = Field<FStringRaw>(o, BioPlanet_MapName);
        if (s.Count <= 1 || !s.Data || s.Count > 128) continue;
        bool known = false;
        for (const auto& e : s_names) if (e.planet == o) { known = true; break; }
        if (known) continue;
        s_names.push_back({ o, i, s.Data, s.Count });
        s.Count = 0;
        ++added;
    }
    if (added) Log("GalaxyLE2: " + std::to_string(added) + " planet map name(s) emptied while we hold the helm (" + std::to_string(s_names.size()) + " in all)");
}

// the PlanetLanding events' outputs off / back (QA 001190: the event still fires, its chain doesn't run)
void BlockEvents(bool on) {
    EngineBridge& eb = EngineBridge::Get();
    if (!on) {
        for (const auto& le : s_events) {
            if (!eb.IsLiveAt(le.evt, le.gobj)) continue;
            auto& outs = Field<TArrayRaw>(le.evt, SeqOp_OutputLinks);
            uint8_t* d = static_cast<uint8_t*>(outs.Data);
            for (int i = 0; d && i < outs.Count && i < static_cast<int>(le.flags.size()); ++i)
                *reinterpret_cast<uint32_t*>(d + static_cast<size_t>(i) * SeqOutputLink_Stride + SeqOutputLink_Flags) = le.flags[i];
        }
        if (!s_events.empty()) Log("GalaxyLE2: " + std::to_string(s_events.size()) + " PlanetLanding event(s) back on");
        s_events.clear();
        return;
    }
    TArray<UObject*>* objs = eb.GObjects();
    UClass* cls = eb.FindClass("BioSeqEvt_GalaxyMap");
    for (int32_t i = 0; cls && objs && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !eb.IsA(o, cls) || eb.IsPendingKill(o) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        if (EngineBridge::FStringToUtf8(Field<FStringRaw>(o, GalaxyMapEvt_sEvent)) != "PlanetLanding") continue;
        bool known = false;
        for (const auto& le : s_events) if (le.evt == o) { known = true; break; }
        if (known) continue;
        LandEvt le{ o, i, {}, Field<int32_t>(o, SeqEvent_TriggerCount) };
        auto& outs = Field<TArrayRaw>(o, SeqOp_OutputLinks);
        uint8_t* d = static_cast<uint8_t*>(outs.Data);
        for (int k = 0; d && k < outs.Count && k < 8; ++k) {
            uint32_t& f = *reinterpret_cast<uint32_t*>(d + static_cast<size_t>(k) * SeqOutputLink_Stride + SeqOutputLink_Flags);
            le.flags.push_back(f);
            f |= SeqOutputLink_bDisabled;
        }
        Log("GalaxyLE2: " + eb.FullPath(o, 12) + " (PlanetLanding) off while we hold the helm");
        s_events.push_back(std::move(le));
    }
}

const char* CodeText(GalaxyActionCode c) {
    switch (c) {
        case GalaxyActionCode::Ok: return "ok";
        case GalaxyActionCode::Declined: return "declined";
        case GalaxyActionCode::Busy: return "busy";
        default: return "failed";
    }
}

// v0.19.159: host: a client pilot's probe launch (probes -1), mineral find or depot purchase, applied to our own counts (the party's).
// Only from the player at the helm, only the game's own kinds and sizes (a probe find was +24..+1290 in QA 001216).
void HostResource(uint8_t slot, const GalaxyActionPacket& p) {
    const std::string who = "Player " + std::to_string(slot + 1);
    GalaxyActionResultPacket r{};
    r.op = p.op;
    r.requestId = p.requestId;
    r.result = GalaxyActionCode::Declined;
    auto send = [&]() { NetManager::Get().SendToSlot(slot, CH_WORLD, r, true); };
    const int res = p.a;
    const bool buy = p.op == GalaxyActionOp::Buy;
    const bool okKind = buy ? (res == 8 || res == 9) && p.b > 0 && p.b <= 1000 && p.c >= 0 && p.c <= 1000000
                            : (res >= 4 && res <= 7 && p.b > 0 && p.b <= 100000) || (res == 8 && p.b < 0 && p.b >= -10) ||
                              (res >= 4 && res <= 7 && p.b < 0 && p.b >= -20000);   // v0.21.127: the pilot's out-of-fuel penalty
    if (PortHelm::Get().Pilot() != slot || !okKind) {
        Log("GalaxyLE2: " + who + "'s " + (buy ? "purchase" : "resource change") + " (" + std::to_string(p.b) + " " + ResName(res) + "): refused (" +
            (PortHelm::Get().Pilot() != slot ? "no helm" : "not a probe, find or purchase") + ")");
        send();
        return;
    }
    UObject* inv = Inventory();
    int32_t have = 0, credits = 0;
    if (!inv || !GetRes(inv, res, have) || !GetRes(inv, 0, credits)) { r.result = GalaxyActionCode::Failed; send(); Log("GalaxyLE2: " + who + "'s resource change: no inventory here"); return; }
    if (buy && credits < p.c) {
        Log("GalaxyLE2: " + who + "'s purchase of " + std::to_string(p.b) + " " + ResName(res) + " for " + std::to_string(p.c) + ": the party has " + std::to_string(credits) + " credits; declined");
        r.a = have;
        send();
        return;
    }
    if (res == 8 && p.b < 0 && have + p.b < 0) { r.a = have; send(); Log("GalaxyLE2: " + who + "'s probe launch: the party has no probes; declined"); return; }
    int32_t change = p.b;
    if (res >= 4 && res <= 7 && change < 0 && have + change < 0) change = -have;   // v0.21.127: a penalty takes at most what the party has
    // v0.21.71 (me2-qa 002294): fuel is each player's own (SFXInventoryManager.CurrentFuel, not resource 9): a client's depot fuel
    // stays on its own game; the party pays its credits here
    bool ok = (buy && res == 9) ? true : (change == 0 ? true : AdjustRes(inv, res, change, false));
    if (ok && buy && p.c > 0) ok = AdjustRes(inv, 0, -p.c, false);
    GetRes(inv, res, r.a);
    r.result = ok ? GalaxyActionCode::Ok : GalaxyActionCode::Failed;
    send();
    const std::string planet = SafeString(p.path);
    Log("GalaxyLE2: " + who + "'s " + (buy ? "purchase: " : "") + std::to_string(p.b) + " " + ResName(res) + (buy ? " for " + std::to_string(p.c) + " credits" : " at " + planet) +
        ": " + (ok ? "applied" : "FAILED") + (res == 9 ? "; the fuel is its own" : "; the party has " + std::to_string(r.a)));   // v0.21.72 (002309)
    if (ok && res >= 4 && res <= 7 && p.b < 0) Status(who + " ran out of fuel: the party lost " + std::to_string(-change) + " " + ResName(res) + ".");
    else if (ok && res >= 4 && res <= 7) Status(who + "'s probe found " + std::to_string(p.b) + " " + ResName(res) + (planet.empty() ? std::string() : " on " + planet) + ".");
    else if (ok && buy) Status(who + " bought " + std::to_string(p.b) + " " + ResName(res) + " for " + std::to_string(p.c) + " credits.");
}

// v0.21.333 (D18): host: the map of the planet with that path (its MapName, what the game's own landing loads); "" = none here
std::string MapOfPlanet(uint32_t hash) {
    EngineBridge& eb = EngineBridge::Get();
    TArray<UObject*>* objs = eb.GObjects();
    UClass* cls = eb.FindClass("BioPlanet");
    for (int32_t i = 0; hash && cls && objs && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !eb.IsA(o, cls) || eb.IsPendingKill(o)) continue;
        const FStringRaw& s = Field<FStringRaw>(o, BioPlanet_MapName);
        if (s.Count <= 1 || !s.Data || s.Count > 128 || Fnv1a32(LowerPath(o).c_str()) != hash) continue;
        return EngineBridge::FStringToUtf8(s);
    }
    return {};
}

void HostLandEnd(bool ok, const std::string& how) {
    HostLand L = s_land;
    s_land = HostLand{};
    Log("GalaxyLE2: our automatic landing at " + L.planet + (ok ? ": " : " FAILED: ") + how);
    COOP_EXPECT_MSG(ok, "D18.autoland", "at " + L.planet + ": " + how);
    if (ok) return;
    Status("Our game couldn't land at " + L.planet + " by itself: open the galaxy map and land there.");
    GalaxyActionResultPacket r{};
    r.op = GalaxyActionOp::Land;
    r.requestId = L.requestId;
    r.result = GalaxyActionCode::Failed;
    if (NetManager::Get().IsSlotReady(L.slot)) NetManager::Get().SendToSlot(L.slot, CH_WORLD, r, true);
}

// The game's own landing (native +0x9FA3E0, read in the image): Active_World = the planet's number, then the Normandy's PlanetLanding
// event with the planet's map name. Its chain (BioD_Nor_103CIC GalaxyMap: the launch checks, the loading film, BioSeqAct_AreaTransition)
// needs no open map.
// v0.21.334 (RUNT 004669: "the map's name 'biop_ptymtl' isn't in our game's name table"): our lookup knows the exact spelling only and finds
// just names that are there already; the game's landing makes the name from the planet's text by this routine, which ignores case and adds a new one
bool GameName(const std::string& text, FNameRaw& out) {
    static const uint8_t kStart[] = { 0x40, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x45, 0x8B, 0xC8, 0xC7, 0x44, 0x24, 0x20, 0x01, 0, 0, 0, 0x45, 0x33, 0xC0, 0x48, 0x8B, 0xD9, 0xE8 };
    const auto at = reinterpret_cast<const uint8_t*>(GetModuleHandleW(nullptr)) + RVA_FNameFromText;
    if (text.empty() || text.size() > 120 || !IsValidReadPtr(at, sizeof kStart) || std::memcmp(at, kStart, sizeof kStart) != 0) return false;
    for (char c : text) if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_') return false;   // a map's name
    const std::wstring wide(text.begin(), text.end());
    FNameRaw n{};
    using Fn = FNameRaw* (*)(FNameRaw*, const wchar_t*, int32_t);
    reinterpret_cast<Fn>(reinterpret_cast<uintptr_t>(at))(&n, wide.c_str(), 1);
    if (_stricmp(EngineBridge::Get().FNameToString(n).c_str(), text.c_str()) != 0) return false;
    out = n;
    return true;
}

bool FireLanding(std::string& how) {
    EngineBridge& eb = EngineBridge::Get();
    TArray<UObject*>* objs = eb.GObjects();
    UClass* cls = eb.FindClass("BioSeqEvt_GalaxyMap");
    UObject* evt = nullptr;
    for (int32_t i = 0; cls && objs && i < objs->Count && !evt; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !eb.IsA(o, cls) || eb.IsPendingKill(o) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        if (EngineBridge::FStringToUtf8(Field<FStringRaw>(o, GalaxyMapEvt_sEvent)) == "PlanetLanding") evt = o;
    }
    if (!evt) { how = "no PlanetLanding event is loaded here"; return false; }
    FNameRaw name{};
    if (!GameName(s_land.map, name)) { how = "the map's name '" + s_land.map + "' couldn't be made in our game's name table"; return false; }
    const std::string used = eb.FNameToString(name);
    UObject* table = PortGame::PlotTable();
    Parms::PlotSetIntByName sw{};
    if (!table || !eb.FindName("Active_World", sw.nmLabel)) { how = "no plot table"; return false; }
    sw.nValue = s_land.world;
    if (!eb.Call(table, "SetIntByName", "BioGlobalVariableTable", &sw)) { how = "Active_World couldn't be set"; return false; }
    Field<FNameRaw>(evt, GalaxyMapEvt_EventParameter) = name;
    // the variable the chain's area transition reads; the event writes it too, but a None there would load nothing
    int vars = 0;
    const TArrayRaw& links = Field<TArrayRaw>(evt, SeqOp_VariableLinks);
    for (int i = 0; links.Data && i < std::min(links.Count, 8); ++i) {
        const TArrayRaw& lv = *reinterpret_cast<TArrayRaw*>(static_cast<uint8_t*>(links.Data) + static_cast<size_t>(i) * SeqVarLink_Stride + SeqVarLink_LinkedVariables);
        for (int k = 0; lv.Data && k < std::min(lv.Count, 8); ++k) {
            UObject* v = static_cast<UObject**>(lv.Data)[k];
            if (v && eb.IsLiveObject(v) && eb.IsA(v, "SeqVar_Name")) { Field<FNameRaw>(v, SeqVarName_NameValue) = name; ++vars; }
        }
    }
    s_land.modeAtFire = eb.CurrentGameMode();
    const int32_t before = Field<int32_t>(evt, SeqEvent_TriggerCount);
    AActor* pawn = static_cast<AActor*>(eb.PlayerPawn());
    bool ok = false;
    for (AActor* origin : { static_cast<AActor*>(eb.WorldInfo()), pawn }) {
        if (!ok && origin) ok = PortGame::ActivateEvent(evt, origin, pawn, nullptr, 0) || Field<int32_t>(evt, SeqEvent_TriggerCount) > before;
    }
    how = eb.NameWithNumber(evt) + " with '" + used + "', Active_World " + std::to_string(s_land.world) + ", " + std::to_string(vars) + " name variable(s), count " +
          std::to_string(before) + " -> " + std::to_string(Field<int32_t>(evt, SeqEvent_TriggerCount)) + (ok ? "" : ": did NOT fire");
    return ok;
}

void HostLandTick(double now) {
    HostLand& L = s_land;
    if (!L.on) return;
    EngineBridge& eb = EngineBridge::Get();
    if (eb.WorldEpoch() != L.epoch) {
        if (L.fired) HostLandEnd(true, "under way (a new world)");
        else { Log("GalaxyLE2: the accepted landing at " + L.planet + " is dropped (another world came first)"); L = HostLand{}; }
        return;
    }
    const int mode = eb.CurrentGameMode();
    if (L.fired) {
        L.modeChanged = L.modeChanged || mode != L.modeAtFire;
        if (now - L.firedMs > 90000.0) {
            if (L.modeChanged) HostLandEnd(true, "its chain ran, but no new world followed in 90 s");
            else HostLandEnd(false, "its event ran, but nothing followed in 90 s");
        }
        return;
    }
    const uint8_t pilot = PortHelm::Get().Pilot();
    if (pilot == 0 || mode == 9 || mode == 10) { Log("GalaxyLE2: the host opened its own map; it lands at " + L.planet + " itself"); L = HostLand{}; return; }
    if (pilot == L.slot && now - L.sinceMs < 15000.0) return;   // their map closes first
    if (now - L.sinceMs < 1500.0) return;
    const bool busy = !eb.WorldSettled() || mode == 7 || mode == 8 || PortGame::IsConversationMode(mode) || PortGame::IsCinematicMode(mode);
    if (busy) {
        L.idleMs = 0;
        if (now - L.sinceMs > 90000.0) HostLandEnd(false, "we were busy for 90 s (game mode " + std::to_string(mode) + ")");
        return;
    }
    if (L.idleMs <= 0) L.idleMs = now;
    if (now - L.idleMs < 500.0) return;
    std::string how;
    if (!FireLanding(how)) { HostLandEnd(false, how); return; }
    L.fired = true;
    L.firedMs = now;
    Status("Landing at " + L.planet + " for Player " + std::to_string(L.slot + 1) + "...");
    Log("GalaxyLE2: automatic landing at " + L.planet + " for Player " + std::to_string(L.slot + 1) + ": " + how);
}

// client: the host accepted: our own map closes as the game's scripts close it (SFXSeqAct_CloseGalaxyMap calls the same function)
void ClientCloseTick(double now) {
    if (s_closeSinceMs <= 0 || now < s_closeNextMs) return;
    EngineBridge& eb = EngineBridge::Get();
    const int mode = eb.CurrentGameMode();
    if ((mode != 9 && mode != 10) || s_closeTries >= 5) {
        Log("GalaxyLE2: our map is " + std::string(mode == 9 || mode == 10 ? "still open after 5 tries; the player closes it" : "closed for the landing"));
        if (mode == 9 || mode == 10) Status("The host lands: close your galaxy map (Escape); you follow when the host lands.");
        s_closeSinceMs = 0;
        return;
    }
    s_closeNextMs = now + 1500.0;
    ++s_closeTries;
    TArray<UObject*>* objs = eb.GObjects();
    UClass* cls = eb.FindClass("BioSFHandler_GalaxyMap");
    int asked = 0;
    for (int32_t i = 0; cls && objs && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !eb.IsA(o, cls) || eb.IsPendingKill(o) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        if (!Field<UObject*>(o, SFHandler_Panel)) continue;   // a handler left from an earlier map
        if (eb.Call(o, "CloseGalaxyMap", "BioSFHandler_GalaxyMap", nullptr)) ++asked;
    }
    Log("GalaxyLE2: the host accepted: our map asked to close (try " + std::to_string(s_closeTries) + ", " + std::to_string(asked) + " handler(s))");
}

void HostAction(uint8_t slot, const GalaxyActionPacket& p) {
    NetManager& net = NetManager::Get();
    auto answer = [slot, &p](GalaxyActionCode code) {
        GalaxyActionResultPacket r{};
        r.op = p.op;
        r.requestId = p.requestId;
        r.result = code;
        NetManager::Get().SendToSlot(slot, CH_WORLD, r, true);
    };
    if (p.op == GalaxyActionOp::Resource || p.op == GalaxyActionOp::Buy) { HostResource(slot, p); return; }   // v0.19.159
    if (p.op == GalaxyActionOp::ProbeHit || p.op == GalaxyActionOp::Deplete) { HostPlanet(slot, p); return; }   // v0.19.176
    if (p.op != GalaxyActionOp::Land) { answer(GalaxyActionCode::Failed); return; }
    const std::string planet = SafeString(p.path);
    if (PortHelm::Get().Pilot() != slot) {
        Log("GalaxyLE2: Player " + std::to_string(slot + 1) + " asked to land at " + planet + " without the helm: refused");
        answer(GalaxyActionCode::Declined);
        return;
    }
    const uint8_t id = p.requestId;
    const GalaxyActionOp op = p.op;
    // v0.21.333 (D18): what our own game needs to land there by itself; without it the host lands by hand, as before
    const int32_t world = p.c;
    const std::string map = world > 0 && world < 1000000 ? MapOfPlanet(p.pathHash) : std::string();
    Log("GalaxyLE2: Player " + std::to_string(slot + 1) + " asks to land at " + planet + " (number " + std::to_string(world) + ", map '" + map + "')");
    const bool asked = PortKismet::Get().AskHostPlayer(slot, "land at " + (planet.empty() ? std::string("a planet") : planet),
        [slot, id, op, planet, world, map](bool accepted, const char* how) {
            GalaxyActionResultPacket r{};
            r.op = op;
            r.requestId = id;
            r.result = accepted ? GalaxyActionCode::Ok : GalaxyActionCode::Declined;
            NetManager::Get().SendToSlot(slot, CH_WORLD, r, true);
            Log("GalaxyLE2: Player " + std::to_string(slot + 1) + "'s landing at " + planet + ": " + (accepted ? "accepted" : "declined") + " (" + how + ")");
            if (!accepted) return;
            if (map.empty()) {
                Status("Player " + std::to_string(slot + 1) + " wants to land at " + planet + ": open the galaxy map when they close theirs, and land there.");
                return;
            }
            if (s_land.on) return;
            s_land = HostLand{};
            s_land.on = true;
            s_land.slot = slot;
            s_land.requestId = id;
            s_land.planet = planet.empty() ? std::string("the planet") : planet;
            s_land.map = map;
            s_land.world = world;
            s_land.epoch = EngineBridge::Get().WorldEpoch();
            s_land.sinceMs = EngineBridge::NowMs();
            Status("The ship lands at " + s_land.planet + " in a few seconds (Player " + std::to_string(slot + 1) + "'s request).");
        });
    if (!asked) { Log("GalaxyLE2: Player " + std::to_string(slot + 1) + "'s landing at " + planet + ": the host is busy"); answer(GalaxyActionCode::Busy); }
    (void)net;
}

// v0.19.159: the host's answer to our resource change: its new count of that kind is the party's, so ours is set to it (and the
// watch's last count, so the change isn't sent back). A Resource/Buy answer doesn't name the kind: the request's is remembered.
void ClientResourceResult(const GalaxyActionResultPacket& r) {
    int res = -1;
    for (size_t i = 0; i < s_resAsks.size(); ++i)
        if (s_resAsks[i].id == r.requestId) { res = s_resAsks[i].res; s_resAsks.erase(s_resAsks.begin() + static_cast<long>(i)); break; }
    if (res < 0) return;
    Log(std::string("GalaxyLE2: the host's answer to our ") + ResName(res) + " change: " + CodeText(r.result) + ", the party has " + std::to_string(r.a));
    if (r.result == GalaxyActionCode::Failed) return;
    UObject* inv = Inventory();
    int32_t have = 0;
    const int idx = ResIndex(res);
    if (!inv || idx < 0 || !GetRes(inv, res, have)) return;
    if (have != r.a && AdjustRes(inv, res, r.a - have, false))
        Log("GalaxyLE2: our " + std::string(ResName(res)) + " set to the party's " + std::to_string(r.a) + " (was " + std::to_string(have) + ")");
    if (s_resKnown) s_res[idx] = r.a;
    if (r.result == GalaxyActionCode::Declined) Status(std::string("The host declined that ") + (r.op == GalaxyActionOp::Buy ? "purchase" : "change") + ": the party's " + ResName(res) + " stay " + std::to_string(r.a) + ".");
}

void ClientResult(const GalaxyActionResultPacket& r) {
    if (r.op == GalaxyActionOp::Resource || r.op == GalaxyActionOp::Buy) { ClientResourceResult(r); return; }
    if (r.op != GalaxyActionOp::Land) return;
    const std::string where = s_lastPlanet.empty() ? std::string("that planet") : s_lastPlanet;
    Log(std::string("GalaxyLE2: the host's answer to our landing: ") + CodeText(r.result));
    switch (r.result) {
        case GalaxyActionCode::Ok:   // v0.21.333 (D18): our map closes and the host's game lands by itself
            Status("The host agreed: the ship lands at " + where + ". Your galaxy map closes.");
            s_closeSinceMs = EngineBridge::NowMs();
            s_closeNextMs = 0;
            s_closeTries = 0;
            break;
        case GalaxyActionCode::Declined: Status("The host declined the landing at " + where + "."); break;
        case GalaxyActionCode::Busy: Status("The host is busy; try the landing again in a moment."); break;
        default: Status("The host's game couldn't land at " + where + " by itself: the host lands there from its own galaxy map."); break;
    }
}

void Register() {
    if (s_registered) return;
    s_registered = true;
    NetManager& net = NetManager::Get();
    net.RegisterHandler(PacketType::GalaxyAction, [](uint8_t slot, const uint8_t* d, size_t) {
        if (!NetManager::Get().IsHost()) return;
        GalaxyActionPacket p; memcpy(&p, d, sizeof(p));
        HostAction(slot, p);
    });
    net.RegisterHandler(PacketType::GalaxyActionResult, [](uint8_t, const uint8_t* d, size_t) {
        if (!NetManager::Get().IsClient()) return;
        GalaxyActionResultPacket r; memcpy(&r, d, sizeof(r));
        ClientResult(r);
    });
}
} // namespace

// v0.19.157: in orbit (camera state 4 = kGalaxyOrbiting), the map's confirm (BIOGUI_EVENT_BUTTON_A = 12, SDK LE2 Engine_classes.h; Return
// lands in orbit, QA 001184) asks the host; every other event is logged (the first 30) so a run shows what Return and a click send
void OnInput(uint8_t nEvent) {
    if (s_inputLogs < 30) { ++s_inputLogs; Log("GalaxyLE2: galaxy map input " + std::to_string(nEvent) + (s_inOrbit ? " (in orbit)" : "")); }
    if (nEvent == 12 && s_inOrbit) { s_askNext = true; s_askHow = "our confirm key in orbit"; }   // v0.21.333: asked on the next tick
    // v0.19.158 (QA 001196: a click on Land, input 48 then 50, gets no answer): a left click in orbit shows the hint again
    static double s_clickHintMs = -1e12;
    if (nEvent == 48 && s_inOrbit && EngineBridge::NowMs() - s_clickHintMs > 5000.0) {
        s_clickHintMs = EngineBridge::NowMs();
        GameState::Get().SetStatus("To land here, press the map's confirm key (Return, or A on a pad): the host is asked. A click on Land does nothing.");
    }
}

void Tick() {
    Register();
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    if (net.IsHost()) HostPendingTick(EngineBridge::NowMs());   // v0.19.177
    if (net.IsHost()) HostLandTick(EngineBridge::NowMs());      // v0.21.333
    else s_land = HostLand{};
    if (net.IsClient()) ClientCloseTick(EngineBridge::NowMs()); else s_closeSinceMs = 0;
    const bool pilot = net.IsClient() && PortHelm::Get().WeArePilot();
    PortHooks::g_galaxyInputArmed.store(pilot);   // v0.19.157
    if (!pilot) {
        s_inOrbit = false;
        s_askNext = false;
        s_resKnown = false;   // v0.19.159: a new helm starts from our counts then
        s_resAsks.clear();
        if (s_blocked) { BlockNames(false); BlockEvents(false); s_blocked = false; Log("GalaxyLE2: our landings are ours again (no helm)"); }
        return;
    }
    const double now = EngineBridge::NowMs();
    if (!s_blocked || now - s_rescanMs > 2000.0) {   // a level streamed in later may bring more planets or events
        s_rescanMs = now;
        BlockNames(true);
        BlockEvents(true);
        s_blocked = true;
    }
    // the planet we orbit or scan, for the request (the landing event's parameter is None)
    if (const PortGame::GalaxySupport* gs = PortGame::GetGalaxySupport(); gs && gs->where) {
        PortGame::GalaxyWhere w;
        const bool on = gs->where(w);
        if (on && (w.state == kGalaxyOrbiting || w.state == kGalaxyScanning) && !w.planet.empty()) s_lastPlanet = w.planet;
        const bool orbit = on && w.state == kGalaxyOrbiting;
        if (orbit && !s_inOrbit)   // v0.19.157: a Land click does nothing here (the map names are empty); the key asks the host
            Status("Landing at " + (w.planet.empty() ? std::string("this planet") : w.planet) + " asks the host: press the map's confirm key (Return, or A on a pad).");
        s_inOrbit = orbit;
    }
    {   // v0.19.159: our probes, finds and purchases while our map is open (galaxy 9 or the scanner 10)
        const int mode = eb.CurrentGameMode();
        if (mode == 9 || mode == 10) WatchResources(now);
        if (mode == 10) WatchScanner();   // v0.19.176
    }
    if (s_askNext) { s_askNext = false; AskHostToLand(s_askHow.c_str()); }
    for (auto& le : s_events) {
        if (!eb.IsLiveAt(le.evt, le.gobj)) continue;
        const int32_t c = Field<int32_t>(le.evt, SeqEvent_TriggerCount);
        if (c == le.count) continue;
        le.count = c;
        AskHostToLand((eb.NameWithNumber(le.evt) + " fired, its chain off").c_str());
    }
}

} // namespace GalaxyLE2
} // namespace ME3Coop
