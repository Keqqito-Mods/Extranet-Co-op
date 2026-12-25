// PortStateNet: see PortStateNet.hpp.
#include "PortStateNet.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Network/PacketDefs.hpp"
#include "EngineBridge.hpp"
#include "PortCombat.hpp"
#include "PortScenes.hpp"
#include "PortGame.hpp"
#include "PortWorld.hpp"
#include "PortSquad.hpp"
#include "SdkLayout.hpp"
#include "StateNet.hpp"
#include "StuckWatch.hpp"
#include "Util/Validation.hpp"

namespace ME3Coop {
namespace PortStateNet {
namespace {

using namespace Sdk;

enum class Kind : uint8_t { Pawn, Player };
struct Entry { Kind kind; uint32_t id; uint8_t slot; std::string name; };

std::vector<Entry> s_work;        // this round's list
bool s_sceneHere = false;         // v0.21.152: a cinematic or conversation plays on this screen (set each tick, before the reports)
// v0.21.47 (ME2: Hammerhead + cover): up to four games' extras, each called every tick
ExtraFn s_extra[4] = {};
HoldFn s_hold = nullptr;
size_t s_next = 0;
double s_builtMs = -1e9;
uint64_t s_epoch = 0;
double s_epochMs = 0;
// v0.21.155 (me1-qa 001963, 001908: 'DIVERGE pawn#fe3e17ae/ff3e1941/fc3e1488 hidden host=1 client=0' after n10's reload): each pawn id is
// named once per world (its path and hidden flag), so a DIVERGE line can be matched to the pawn
std::unordered_set<uint32_t> s_named;

constexpr double kRebuildMs = 2000.0;   // the list is rebuilt this often (pawns come and go)
constexpr size_t kPerTick = 8;          // entries reported per tick (each 3-4 values)
constexpr double kSectionQuietMs = 10000.0;   // v0.21.48: players' places and weapons settle this long after a vehicle section
std::unordered_map<std::string, double> s_vehicleUntilMs;   // v0.21.49: player name -> until when it waits after being a vehicle
constexpr double kSettleMs = 3000.0;    // nothing reported for this long after a new world (each screen loads at its own pace)

std::string PawnName(uint32_t id) {
    char b[24];
    std::snprintf(b, sizeof(b), "pawn#%08x", id);
    return b;
}

void Build() {
    s_work.clear();
    s_next = 0;
    for (const auto& [pawn, id] : PortCombat::Get().IdCache()) {
        (void)pawn;
        s_work.push_back(Entry{ Kind::Pawn, id, 0, PawnName(id) });
    }
    for (uint8_t slot = 0; slot < kMaxPlayers; ++slot)
        s_work.push_back(Entry{ Kind::Player, 0, slot, "player" + std::to_string(slot + 1) });
}

void ReportPawnState(const std::string& name, APawn* p, bool withWeapon) {
    EngineBridge& eb = EngineBridge::Get();
    // v0.21.149 (me1-qa batch 1, 001896: 'DIVERGE player2 hidden host=1 client=0' while the client rode the host's Mako): a pawn in
    // a vehicle has no hidden/location of its own worth comparing (each screen parks or hides a rider its own way)
    // Also while our own player pawn is a vehicle (the host drives the Mako, a client rides our copy of it): a vehicle section hides
    // the squad its own way on each screen, so players' hidden flags aren't compared then
    UObject* veh = Field<UObject*>(p, Pawn_DrivenVehicle);
    const bool riding = veh && eb.IsLiveObject(veh);
    APawn* me = eb.PlayerPawn();
    const bool section = withWeapon && me && eb.IsLiveObject(me) && eb.IsA(me, "Vehicle");
    // v0.21.48 (ME2, me2-qa 002006/001996: 'DIVERGE player1 location' 13-65 s and 'player1 weapon VehicleMissileLauncher vs
    // HandCannon' through the Hammerhead drive): the host's player1 is the vehicle it possesses, a client's is the host's Shepard
    // copy, so the two never name the same thing. A player that is a vehicle reports nothing (the vehicles have their own names:
    // ME2's hammer<n>), and no hidden/location/weapon for kSectionQuietMs after it stops being one (Shepard put back beside it).
    // v0.21.49 (me1-code: the first form muted every player while our own pawn was a vehicle, and with it ME1's G6 check, an on-foot
    // client squadmate while the host drives the Mako): only the player that was the vehicle waits
    const double now = EngineBridge::NowMs();
    if (withWeapon && eb.IsA(p, "Vehicle")) { s_vehicleUntilMs[name] = now + kSectionQuietMs; return; }   // not its health either
    const auto vq = s_vehicleUntilMs.find(name);
    const bool vehicleQuiet = withWeapon && vq != s_vehicleUntilMs.end() && now < vq->second;
    if (vehicleQuiet) withWeapon = false;
    if (!riding && !vehicleQuiet) {
        const bool hidden = (Field<uint32_t>(p, Actor_HiddenFlags) & Actor_bHidden) != 0;
        if (!section) StateNet::Report(name, StateNet::Field::Hidden, hidden ? 1 : 0);
        // v0.21.149 (001898: 'player2 location host=(0,0,0)' while a scene borrowed Kaidan): a pawn parked at the origin isn't placed
        const FVector at = eb.Location(p);
        // v0.21.151 (me1-qa 001913: during the Eden ambush scene player1 and 4 pawns read ~0.13x the host's location on the client for
        // 10-13 s): a pawn a matinee moves (PHYS_Interpolating) has no location of its own worth comparing
        const bool matinee = Field<uint8_t>(p, Actor_Physics) == Physics_Interpolating;
        // v0.21.152 (001921): nor a hidden pawn (a rider hidden in the Mako, a parked copy): where it stands isn't seen anywhere
        // v0.21.152 (me1-qa 001929: the ambush's copies still read a fraction of the host's location, physics not Interpolating):
        // no locations at all while a scene plays here; the last value from before the scene stays until it goes stale
        if (!s_sceneHere && !matinee && !hidden && std::fabs(at.X) + std::fabs(at.Y) + std::fabs(at.Z) > 1.0f) StateNet::ReportLocation(name, at.X, at.Y, at.Z);
    }
    if (withWeapon && name == "player1" && NetManager::Get().IsClient()) {
        // ME1 v0.21.200 (E2377-1): our copy of the host's Shepard keeps its own health; what we know of his is the last vitals
        // packet (the co-op bar shows it), so that is compared
        const PlayerVitalsEntry* v = PortSquad::Get().HostVitals();
        if (v && v->healthMax > 0)
            StateNet::Report(name, StateNet::Field::Health, static_cast<int32_t>(std::clamp(v->health / v->healthMax, 0.0f, 1.0f) * 1000.0f),
                             v->shields >= 0 && v->shieldsMax > 0 ? static_cast<int32_t>(std::clamp(v->shields / v->shieldsMax, 0.0f, 1.0f) * 1000.0f) : -1);
    } else if (eb.IsDead(p)) {
        StateNet::Report(name, StateNet::Field::Health, 0, -1);
    } else {
        float h = eb.GetHealth(p), hm = eb.GetMaxHealth(p);
        // ME1 v0.21.181 (me1-qa 002198: Flux bystanders read 'health host=999 client=10' for minutes: the host's hold 1 of max 1, our
        // copies the host's 1 (PortCombat writes the host's health, not its maximum) of their own max 100): a client's copy of a host
        // pawn is measured against the host's maximum when it can hold that much (a smaller own maximum, a clamped stand-in, stays its own)
        if (NetManager::Get().IsClient()) {
            const float hostMax = PortCombat::Get().HostMaxHealth(p);
            if (hostMax > 0 && hm >= hostMax) hm = hostMax;
        }
        if (h >= 0 && hm > 0) {
            const float s = eb.GetShields(p), sm = eb.GetMaxShields(p);
            const int32_t hp = static_cast<int32_t>(std::clamp(h / hm, 0.0f, 1.0f) * 1000.0f);
            const int32_t sp = (s >= 0 && sm > 0) ? static_cast<int32_t>(std::clamp(s / sm, 0.0f, 1.0f) * 1000.0f) : -1;
            StateNet::Report(name, StateNet::Field::Health, hp, sp);
        }
    }
    // v0.21.148 (me2-qa 001900/001901: 'SFXWeapon_AntiMatRifle' vs none around claims): a weapon only when the pawn holds one; a
    // copy with none (holstered, or its weapon not given yet) isn't compared
    if (withWeapon) { const std::string w = eb.WeaponClassName(p); if (!w.empty()) StateNet::ReportText(name, StateNet::Field::Weapon, w); }
}

void ReportEntry(const Entry& e) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* p = nullptr;
    if (e.kind == Kind::Pawn) {
        p = PortCombat::Get().PawnByNetId(e.id);
        if (!p || !eb.IsLiveObject(p) || !PortCombat::Get().IsAuthorityPawn(p)) return;
        if (s_named.size() < 60 && s_named.insert(e.id).second)
            Log("PortStateNet: " + e.name + " is " + eb.FullPath(p) + " (hidden " +
                std::to_string((Field<uint32_t>(p, Actor_HiddenFlags) & Actor_bHidden) != 0 ? 1 : 0) + ")");
        ReportPawnState(e.name, p, false);
        return;
    }
    // a player: the host and every ready client; a client reports the slots it has a pawn for (missing values aren't compared)
    NetManager& net = NetManager::Get();
    if (net.IsHost() && e.slot != 0 && !net.IsSlotReady(e.slot)) return;
    p = PortSquad::Get().PawnForSlot(e.slot);
    // v0.21.167 (me1-qa 002073, ME1's Normandy hub: 'DIVERGE player1 hidden host=0 client=1' and a 1144-unit location gap): in ME1's
    // hubs a client's own Shepard hides by design and the host body stands in for the host (PortGame::HostBody; ME2: never)
    // v0.21.168 (me1-qa 002106: 'DIVERGE player1 hidden host=0 client=1' for 10 s through the client's own galaxy-map travel
    // scene): a host body we hid ourselves (our scenes, a squadmate we control, watching the host) reports nothing
    if (e.slot == 0 && net.IsClient())
        if (APawn* body = PortGame::HostBody(); body && eb.IsLiveObject(body)) {
            if (Field<uint32_t>(body, Actor_HiddenFlags) & Actor_bHidden) return;
            p = body;
        }
    if (!p || !eb.IsLiveObject(p)) return;
    // v0.21.118 (me2-qa 002969, Arrival by `open`): a client playing its own Shepard as the fallback (the host has no squad here)
    // walks it freely: it isn't the host's copy, so player1 isn't compared then
    if (e.slot == 0 && net.IsClient() && p == eb.PlayerPawn()) return;
    ReportPawnState(e.name, p, true);
}

// Automation item 2: what keeps our player from playing now, for StuckWatch. The conversation's id is its resref (the same
// conversation on every screen); a cinematic has no id yet (0 = any). A black screen up in normal play is an orphan fade.
void ObserveStuck() {
    EngineBridge& eb = EngineBridge::Get();
    using StuckWatch::Kind;
    if (s_hold) {
        Kind k = Kind::None;
        uint32_t id = 0;
        std::string detail;
        if (s_hold(k, id, detail)) { StuckWatch::Observe(k, id, detail); return; }
    }
    APawn* me = eb.PlayerPawn();
    if (me && eb.IsLiveObject(me) && eb.IsDownOrDead(me)) { StuckWatch::Observe(Kind::Dead, 0, ""); return; }
    const int mode = eb.CurrentGameMode();
    PortGame::ConvState cs;
    // ME2 v0.21.40 (me2-code, me2-qa 001969-001971: the host's ambient 494 in a hub room): an ambient conversation isn't a talk that
    // holds the player; the mode falls through to the checks below (ME1's ambient is always false)
    if (mode >= 0 && PortGame::IsConversationMode(mode) && !(PortGame::ReadConversation(cs) && cs.active && cs.ambient)) {
        const bool have = PortGame::ReadConversation(cs) && cs.active;
        StuckWatch::Observe(Kind::Conversation, have ? static_cast<uint32_t>(cs.resRef) : 0u,
                            std::string("mode ") + PortGame::ModeName(mode) + (have ? ", conversation " + std::to_string(cs.resRef) : std::string()));
        return;
    }
    if (mode >= 0 && PortGame::IsCinematicMode(mode)) { StuckWatch::Observe(Kind::Cinematic, 0, std::string("mode ") + PortGame::ModeName(mode)); return; }
    // ME2 v0.21.232 (me2-qa 004005: 10 STUCK menu lines in 10 min): a client at the title screen waits for the host's save there
    if (NetManager::Get().IsClient() && _stricmp(eb.MapName().c_str(), "EntryMenu") == 0) { StuckWatch::Observe(Kind::None, 0, ""); return; }
    if (mode >= 0 && (PortGame::IsMenuMode(mode) || PortGame::IsGalaxyMode(mode))) { StuckWatch::Observe(Kind::Menu, 0, PortGame::ModeName(mode)); return; }
    float alpha = 0;
    int bsMode = 0;
    // v0.21.148 (me1-qa 001887: a fully black screen read 'UP (mode 1, alpha 0.50)', so 0.99 never matched): up at any alpha; the
    // 20 s StuckWatch needs leaves out the game's own short fades
    // v0.21.148 (me2-qa: the host's own intro fade read 'STUCK orphan-fade for 33 s'): not while a cinematic of ours plays
    std::string scene;
    const bool up = PortWorld::Get().BlackScreenUp(&alpha, &bsMode);
    const bool cine = up && PortScenes::Get().OurCinematicPlaying(&scene);
    // v0.21.150 (me1-qa 001910: E2248-2 failed again, 'now none' with the probe's black screen UP at alpha 0.50): each change of the
    // verdict is logged with its reason, so the next run says which part decides
    static int s_fadeVerdict = 0;   // 0 down, 1 counted, 2 up but a cinematic of ours plays, 3 up at alpha 0
    const int verdict = !up ? 0 : cine ? 2 : alpha > 0.0f ? 1 : 3;
    if (verdict != s_fadeVerdict) {
        static int s_fadeLogs = 0;
        if (++s_fadeLogs <= 40)
            Log("PortStateNet: black screen " + std::string(verdict == 0 ? "down (or no handler found)" : verdict == 1 ? "up: counts for StuckWatch" :
                verdict == 2 ? "up, not counted: our cinematic " + scene + " plays" : "up at alpha 0, not counted") +
                " (mode " + std::to_string(bsMode) + ", alpha " + std::to_string(static_cast<int>(alpha * 100)) + "%, game mode " +
                (mode >= 0 ? PortGame::ModeName(mode) : "?") + ")");
        s_fadeVerdict = verdict;
    }
    if (verdict == 1) {
        StuckWatch::Observe(Kind::OrphanFade, 0, "black screen up (mode " + std::to_string(bsMode) + ", alpha " + std::to_string(static_cast<int>(alpha * 100)) + "%) in game mode " + (mode >= 0 ? PortGame::ModeName(mode) : "?"));
        return;
    }
    StuckWatch::Observe(Kind::None, 0, "");
}

} // namespace

void RegisterExtra(ExtraFn fn) {
    for (ExtraFn& e : s_extra) if (!e || e == fn) { e = fn; return; }
    Log("PortStateNet: more than four extras; one left out");
}
bool SceneHere() { return s_sceneHere; }
void RegisterHold(HoldFn fn) { s_hold = fn; }

void Tick() {
    NetManager& net = NetManager::Get();
    if (!net.IsHost() && !net.IsClient()) { s_work.clear(); StuckWatch::Tick(); return; }
    ObserveStuck();
    StuckWatch::Tick();   // item 2: reports our mode to StateNet, decides STUCK (every tick, also while a new world settles)
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    if (eb.WorldEpoch() != s_epoch) { s_epoch = eb.WorldEpoch(); s_epochMs = now; s_work.clear(); s_named.clear(); s_builtMs = -1e9; }
    if (now - s_epochMs < kSettleMs) return;
    if (now - s_builtMs >= kRebuildMs || s_next >= s_work.size()) {
        if (now - s_builtMs >= kRebuildMs || s_work.empty()) { Build(); s_builtMs = now; }
        else s_next = 0;
    }
    {
        const int gm = eb.CurrentGameMode();
        std::string scene;
        s_sceneHere = (gm >= 0 && (PortGame::IsCinematicMode(gm) || PortGame::IsConversationMode(gm))) || PortScenes::Get().OurCinematicPlaying(&scene);
        // v0.21.153 (me1-qa 001938: one ambush pawn still diverged, reported 5 s into the scene before ours showed here): a client also
        // keeps quiet while the host reports itself in a conversation or cinematic (StuckWatch's mode.player1 through StateNet)
        // v0.21.154 (me1-qa 001942: the quiet still came 1-6 s late: the host's mode.player1 rides StateNet's 1 s digests): the host's
        // cutscene state as PortSquad has it from the cutscene sync, which arrives at the scene's start
        if (!s_sceneHere && net.IsClient() && PortSquad::Get().HostInCinematic()) s_sceneHere = true;
        int32_t hm[3] = {};
        if (!s_sceneHere && net.IsClient() && StateNet::PeerValue(kSlotHost, "mode.player1", StateNet::Field::Mode, hm))
            s_sceneHere = hm[0] == static_cast<int32_t>(StuckWatch::Kind::Conversation) || hm[0] == static_cast<int32_t>(StuckWatch::Kind::Cinematic);
    }
    for (size_t k = 0; k < kPerTick && s_next < s_work.size(); ++k) ReportEntry(s_work[s_next++]);
    for (ExtraFn e : s_extra) if (e) e();
}

} // namespace PortStateNet
} // namespace ME3Coop
