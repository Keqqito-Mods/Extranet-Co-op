// v0.20.113 (D2): the Mako gunner seat. See MakoGunnerLE1.hpp and docs/LE1/DESIGN_mako_gunner_2026-11-11.md.
// Dump references (E:\ME LE 1 Dump): SFXGame.txt BioVehicleBase.Tick (the guns fire from Controller.bFire and
// BioPlayerController.bFireCannon), SFXGameModeVehicle.FireCannon #26785 (sets bFireCannon), BioWeaponRanged.GetAdjustedAim #10693,
// Engine.txt PlayerController.IgnoreLookInput #4720 (a counter, never below 0), GetPlayerViewPoint #4222.
#include "MakoGunnerLE1.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>
#include <windows.h>

#include "Core/Hooks.hpp"
#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Gamepad.hpp"
#include "PortPad.hpp"
#include "PortCombat.hpp"
#include "PortGame.hpp"
#include "PortSquad.hpp"
#include "SdkLayout.hpp"

namespace ME3Coop {
extern FVector g_vehLastPlace, g_vehLastPlaceAt;   // v0.21.28: EngineBridgeGame.cpp
extern double g_vehLastPlaceMs;
extern APawn* g_vehLastPlaced;

namespace MakoSplit {   // EngineBridgeGame.cpp's detour (v0.20.110/111, v0.20.113)
extern std::atomic<uint32_t> g_vpName;
extern std::atomic<UObject*> g_viewPc;
extern FRotator g_gunner;
extern FVector g_vehLoc;
extern std::atomic<uint32_t> g_adjAimName;
extern UObject* g_weapons[4];
extern FVector g_aimPoint;
extern int g_viewShots;
extern int g_shotsBy[4];
extern std::atomic<uint32_t> g_tickName;
extern UObject* g_fireVeh;
extern UObject* g_firePc;
extern int g_fireMode;
extern uint8_t g_fireBits;
extern int g_fireTicks;
extern bool g_footAim;
}

namespace MakoGunnerLE1 {

using namespace Sdk;

namespace {

// v0.20.114 (E113-1, 001099: F is the game's PC_VehicleLeaveWorld in the Vehicle mode, SFXGameModeVehicle.LeaveWorld #26790 fires
// BioSeqEvt_VehicleLeaveWorld): the seat key is the first of these the game's Vehicle mode doesn't bind and the mod doesn't use
// (its defaults: B ping (v0.21.322; G before), K squad menu, F7/F8, F11, Insert, Enter, Alt+1..4, digits for votes). Polled, our window in focus.
constexpr char kSeatKeyCandidates[] = "HJLUYNOP";
uint32_t s_seatKey = 0;
constexpr uint32_t kPadSeat = 0x0200;   // v0.21.2: XINPUT_GAMEPAD_RIGHT_SHOULDER, with Back (PortPad)          // 0 until the Vehicle mode's bindings were read
std::string s_seatKeyName = "H";
constexpr double kAimEveryMs = 33.0;          // a gunner's aim to the host, ~30 a second
constexpr double kPauseAfterMs = 1000.0;      // host: no aim for 1 s -> the guns go back to the host (the user, 11 Nov)
constexpr double kFreeAfterMs = 10000.0;      // host: no aim for 10 s -> the seat is free
constexpr double kStateEveryMs = 1000.0;      // host: the seat state to everyone
constexpr float kAimReach = 60000.0f;         // BioWeaponRanged.m_fVehicleFireDistance (SFXGame.txt, the Mako's guns)
constexpr float kNoHitDistance = 20000.0f;    // a view line that hits nothing: a point this far out

bool s_registered = false;
int s_logs = 0;
void Note(const std::string& s) { if (s_logs < 200 && ++s_logs) Log("MakoGunner: " + s); }

// ---- host ----
uint8_t s_gunner = 0xFF;          // the seated player's slot
bool s_paused = false;
double s_lastAimMs = 0, s_lastStateMs = 0;
uint32_t s_lastSeq = 0;
FVector s_aim;
uint32_t s_targetId = 0;
uint8_t s_fire = 0;
uint64_t s_seatEpoch = 0;
bool s_weSetView = false;
int s_aimPackets = 0;
uint32_t s_lastLoggedTarget = 0;
// v0.21.2 (DECISIONS 2683d765 item 2: the gunner's own shots on its screen): the per-weapon shot counts already sent to the gunner
int s_shotsSent[4] = {};
double s_lastShotSendMs = 0;
int s_shotPackets = 0;

// ---- client ----
uint8_t s_stateGunner = 0xFF;     // the host's last state
bool s_statePaused = false;
bool s_asked = false;             // we asked for the seat, no answer yet
double s_askedMs = 0;
bool s_seated = false;
int s_lookUnlocks = 0;            // IgnoreLookInput(false) calls we made (given back at the end)
double s_lastAimSentMs = 0;
uint32_t s_seq = 0;
bool s_keyWasDown = false;
bool s_toggleRequest = false;     // the probe's press
bool s_bindNoted = false;
uint32_t s_exitVk = 0;             // v0.21.127 (G9): the Vehicle mode's TryExitVehicle key (a letter or digit), blocked on clients
std::string s_exitKeyName;
bool s_exitBlocked = false;
// v0.21.146 (the pad's Mako exit, open since G9): the pad's buttons are bindings named XboxTypeS_* (SFXGame.txt's key list, #79095ff);
// one whose command names TryExitVehicle or one of its aliases gets a sentinel name while a client rides the host's Mako, put back after
std::vector<std::string> s_exitTargets;   // "tryexitvehicle" + the aliases found by NoteSeatKeyBinding (lower case)
struct PadExitBind { UObject* mode; int index; Sdk::FNameRaw name; std::string key, cmd; };
std::vector<PadExitBind> s_padExitBinds;  // the bindings we renamed (restored at unblock)
constexpr int32_t kPadBlockedNumber = 0x7C0E;   // the sentinel: FName "None" with this number (no key press is ever named so)
int s_sent = 0;
bool s_suppressNoted = false;
bool s_ownFireNoted = false;   // v0.21.4
// v0.21.2: the host's shots for us, played on our copy of its Mako (effects only)
double s_shotsUntilMs = 0;        // our copy's guns show firing until then; then WeaponStoppedFiring
uint8_t s_shotWeapons = 0;        // the weapons we played shots on (bit k), to stop
int s_shotsPlayed = 0;
int s_shotPacketsIn = 0, s_shotsPlayedTotal = 0;   // v0.21.3 (me1-qa 001321): counts for `mako seat info`
bool s_padWasDown = false;
bool s_probeGod = false;
// v0.21.30 (the user's second fix queue item 7, the 13-14 Nov G2: "the turret is synced from the host to each client, but not
// between the clients"): host: when the turret aim was last sent to the clients; client: the host's turret aim and when it came
double s_turretSendMs = 0, s_hostTurretMs = 0;
FVector s_hostTurretAim;
int s_turretLogs = 0;
bool s_clientViewSet = false;
uint8_t s_hostTurretFire = 0;   // v0.21.33: the host's fire keys with its turret aim
bool s_hostFireNoted = false;   // v0.21.31: we feed our copy's turret the host's aim
int32_t s_godHealth = 0;           // v0.21.10 (001389: the Mako's HealthMax reads 0): the health held, the most seen since god on           // v0.21.9 (me1-qa 001375: the turrets destroyed the host's Mako in 8 s): `mako seat god on|off`
double s_probeFireUntilMs = 0;    // v0.21.3: the probe's `mako seat fire gun|cannon <s>`: these fire bits held until then
uint8_t s_probeFire = 0;
double s_muteUntilMs = 0;         // the probe's `mako seat mute <s>`: no aim sent until then
// v0.21.41 (G6, the user's option 1: a co-op player may stay on foot while the host drives, and rejoins at the host's next exit or
// with Use beside the Mako; QA 001486/001500/001509: one squad member out of the Mako stays out, SquadEnter puts it back, a death
// on foot changes nothing while the host drives). The host keeps a mask of the players on foot (sent in State's targetNetId).
uint32_t s_footKey = 0;
std::string s_footKeyName = "J";
uint32_t s_hostFootMask = 0;      // host: bit s = Player s+1 is on foot by choice
uint64_t s_hostFootEpoch = 0;
uint32_t s_hostFootEver = 0;      // v0.21.45 (001520 (b)): the players who were on foot in this world (the far filter stays off for them)
uint64_t s_hostFootEverEpoch = 0;
bool s_footWant = false;          // client: we asked to be (or are) on foot
bool s_footConfirmed = false;     // client: the host's state has our bit
double s_footAskMs = 0;
bool s_footKeyWas = false, s_footUseWas = false;
// v0.21.275 (me1-qa 003349, X57: the host's Mako at half health and repairing; the client's Mako HUD showed it untouched the whole
// time): the host's Mako health and shields ride in State (aim[0..2], kMakoSeatVitals) and our copy takes them
float s_vitSentHealth = -1.0f, s_vitSentShields = -1.0f;   // host: what the last State carried
double s_vitSentMs = 0;
float s_hostMakoHealth = -1.0f, s_hostMakoHealthMax = -1.0f, s_hostMakoShields = -1.0f;   // client: the host's last numbers
double s_hostMakoVitalsMs = 0;
int s_vitalsLogs = 0;
constexpr double kVitalsEveryMs = 250.0;      // host: a State with new numbers at most 4 times a second (besides the 1 s one)
constexpr double kVitalsFreshMs = 3000.0;     // client: the host's numbers are applied while this fresh

AActor* OurVehicle(UObject** behavior = nullptr) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = eb.PlayerPawn();
    if (behavior) *behavior = nullptr;
    if (!me || !eb.IsLiveObject(me) || !eb.IsA(me, "BioVehicleBase")) return nullptr;
    UObject* beh = Field<UObject*>(me, Vehicle_Behavior);
    if (behavior) *behavior = (beh && eb.IsLiveObject(beh)) ? beh : nullptr;
    return me;
}

} // namespace

// v0.21.275: a vehicle behaviour's health (BioEpicPawnBehavior.GetCurrentHealth / GetMaxHealth: the vehicle isn't a BioPawn, its
// numbers are m_PawnAttributes', SFXGame.txt BioVehicleBehaviorBase.ProxyTakeDamage #24567) and shields (m_oShield.m_pAttributes.
// m_DamageCapacity, BioActorBehavior); -1 where it can't be read
bool ReadVehicleVitals(UObject* beh, float& health, float& healthMax, float& shields) {
    EngineBridge& eb = EngineBridge::Get();
    health = healthMax = shields = -1.0f;
    if (!beh || !eb.IsLiveObject(beh) || !eb.IsA(beh, "BioEpicPawnBehavior")) return false;
    Parms::FloatReturn h{ -1.0f }, m{ -1.0f };
    if (!eb.Call(beh, "GetCurrentHealth", "BioEpicPawnBehavior", &h) || !eb.Call(beh, "GetMaxHealth", "BioEpicPawnBehavior", &m)) return false;
    health = h.ReturnValue;
    healthMax = m.ReturnValue;
    UObject* sh = Field<UObject*>(beh, Behavior_Shield);
    UObject* at = sh && eb.IsLiveObject(sh) ? Field<UObject*>(sh, Shield_Attributes) : nullptr;
    if (at && eb.IsLiveObject(at) && eb.IsA(at, "BioAttributesShield")) shields = Field<float>(at, ShieldAttr_DamageCapacity);
    return std::isfinite(health) && std::isfinite(healthMax);
}

namespace {

bool NameIndex(const char* name, std::atomic<uint32_t>& slot) {
    if (slot.load() != 0xFFFFFFFFu) return true;
    FNameRaw n{};
    if (!EngineBridge::Get().FindName(name, n)) return false;
    slot.store(n.Index);
    return true;
}

int32_t RotUnits(double radians) { return static_cast<int32_t>(radians * (32768.0 / 3.14159265358979)) & 0xFFFF; }

void SendState(int toSlot = -1) {
    MakoGunnerPacket p{};
    p.op = MakoGunnerOp::State;
    p.gunnerSlot = s_gunner;
    p.fire = s_paused ? kMakoSeatPaused : 0;
    p.targetNetId = s_hostFootMask;   // v0.21.41: the players on foot
    {   // v0.21.275: our Mako's health and shields, for the clients' copies (their Mako HUD)
        UObject* beh = nullptr;
        float h, hm, sh;
        if (OurVehicle(&beh) && ReadVehicleVitals(beh, h, hm, sh) && hm > 0.0f) {
            p.fire |= kMakoSeatVitals;
            p.aim[0] = h; p.aim[1] = hm; p.aim[2] = sh;
            s_vitSentHealth = h; s_vitSentShields = sh; s_vitSentMs = EngineBridge::NowMs();
        }
    }
    NetManager& net = NetManager::Get();
    if (toSlot >= 0) net.SendToSlot(static_cast<uint8_t>(toSlot), CH_COMBAT, p, true);
    else net.Broadcast(CH_COMBAT, p, true);
}

void HostViewOff() {
    if (s_weSetView) {
        MakoSplit::g_viewPc.store(nullptr);
        s_weSetView = false;
    }
    if (MakoSplit::g_fireMode == 1) { MakoSplit::g_fireMode = 0; MakoSplit::g_fireVeh = nullptr; MakoSplit::g_firePc = nullptr; }
}

void HostUnseat(const std::string& why) {
    if (s_gunner == 0xFF) return;
    Note("Player " + std::to_string(s_gunner + 1) + " leaves the gun (" + why + "); the host fires again (" +
         std::to_string(s_aimPackets) + " aim packets, " + std::to_string(MakoSplit::g_viewShots) + " shots aimed, " +
         std::to_string(MakoSplit::g_fireTicks) + " ticks fired by the gunner)");
    s_gunner = 0xFF;
    s_paused = false;
    HostViewOff();
    SendState();
    s_lastStateMs = EngineBridge::NowMs();
}

// The host can offer the seat: it drives the Mako, in the Vehicle mode, no scene.
bool HostInMako(std::string* why) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* beh = nullptr;
    if (!OurVehicle(&beh) || !beh) {
        // v0.20.134 (E114-1's nit): leaving the Mako gives the host its Shepard (SFXPawn_Player); during a load it holds another pawn
        // for a moment, which read "the host left the Mako"
        APawn* pawn = eb.PlayerPawn();
        if (why) *why = !pawn ? "the host has no pawn (a load or a map change)"
                      : eb.IsA(pawn, "SFXPawn_Player") ? "the host left the Mako" : "the host's pawn changed (a load or a map change)";
        return false;
    }
    const int mode = eb.CurrentGameMode();
    if (mode != 1) {
        if (why) *why = PortGame::IsCinematicMode(mode) || PortGame::IsConversationMode(mode) ? "a scene started" : std::string("the game mode is ") + PortGame::ModeName(mode);
        return false;
    }
    if (!eb.PC()) { if (why) *why = "no controller"; return false; }
    return true;
}

// v0.21.41 (G6): Player `slot`'s squadmate out of our Mako (the steps QA's `mako out` proved, 001486): no base, not hard-attached,
// collision and world collision on, visible, walking, beside the Mako; its player's transforms drive it from here (a puppet)
void HostFootOut(uint8_t slot) {
    EngineBridge& eb = EngineBridge::Get();
    AActor* veh = OurVehicle();
    APawn* t = PortSquad::Get().FindCompanion(PortSquad::Get().ClaimOf(slot));
    if (!veh || !t || !eb.IsLiveObject(t) || !eb.IsA(t, "BioPawn")) { Note("Player " + std::to_string(slot + 1) + " on foot: no squadmate pawn of theirs here"); return; }
    Parms::SetBase b{};
    eb.Call(t, "SetBase", "Actor", &b);
    Parms::SetHardAttach ha{ 0 };
    eb.Call(t, "SetHardAttach", "Actor", &ha);
    Field<uint32_t>(t, Actor_CollideFlags) |= Actor_bCollideWorld;
    Parms::SetCollision c{ 1, 1, 0 };
    eb.Call(t, "SetCollision", "Actor", &c);
    Parms::SetHidden h{ 0 };
    eb.Call(t, "SetHidden", "Actor", &h);
    const FVector at = eb.Location(veh);
    const double yaw = Field<FRotator>(veh, Actor_Rotation).Yaw * (3.14159265358979 / 32768.0);
    Parms::SetLocation sl{ { at.X - static_cast<float>(std::sin(yaw) * 400.0), at.Y + static_cast<float>(std::cos(yaw) * 400.0), at.Z + 100.0f }, 0 };
    eb.Call(t, "SetLocation", "Actor", &sl);
    Field<FVector>(t, Actor_Velocity) = FVector(0, 0, 0);
    Parms::SetPhysics ph{ Physics_Walking, {} };
    eb.Call(t, "SetPhysics", "Actor", &ph);
    // v0.21.419 (E4687-1, RUNT 004687: Wrex on foot beside the host's Mako took no damage): getting in switched his damage and the enemies' aim at
    // him off (BioVehicleBase.AttachDriver, SFXGame.txt #24673); on again as its DetachDriver does. The count never goes below 0 (exe 0xbab930), and
    // SquadEnter detaches everybody before it attaches them (0xb4e4a0), so the way back in and the host's own exit stay right.
    if (UObject* tb = Field<UObject*>(t, BioPawn_Behavior); tb && eb.IsLiveObject(tb) && eb.IsA(tb, "BioActorBehavior"))
        Field<uint32_t>(tb, Behavior_Flags274) &= ~(Behavior_bTargetable | Behavior_bTargetableOverride);
    PortGame::SetNoDamage(t, false);
    Note("Player " + std::to_string(slot + 1) + " stays on foot: " + eb.NameWithNumber(t) + " out of the Mako" + (sl.ReturnValue ? "" : " (SetLocation refused)"));
}
// v0.21.41: the squad back into our Mako (BioVehicleBehaviorBase.SquadEnter with the driver's squad, QA's Q4)
void HostSquadEnter(const std::string& why) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* beh = nullptr;
    AActor* veh = OurVehicle(&beh);
    APawn* drv = veh ? Field<APawn*>(veh, Vehicle_Driver) : nullptr;
    UObject* pb = drv && eb.IsLiveObject(drv) && eb.IsA(drv, "BioPawn") ? Field<UObject*>(drv, BioPawn_Behavior) : nullptr;
    UObject* squad = pb && eb.IsLiveObject(pb) ? Field<UObject*>(pb, EpicBehavior_Squad) : nullptr;
    if (!beh || !squad || !eb.IsLiveObject(squad)) { Note("squad back in (" + why + "): no Mako with a squad here"); return; }
    Parms::SquadEnter se{ squad };
    const bool ok = eb.Call(beh, "SquadEnter", "BioVehicleBehaviorBase", &se);
    Note("squad back in the Mako (" + why + "): SquadEnter " + (ok ? "called" : "FAILED"));
}

void HostTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    std::string why;
    const bool inMako = HostInMako(&why);
    if (s_hostFootMask) {   // v0.21.41: the section ended, a new world, or a player left: off foot
        // v0.21.44 (ME1 QA 001516 (c): a State sent here made the client hide its squadmate on our exit): no State; the client's own
        // end of the section clears it, keeping its squadmate out
        if (!inMako || eb.WorldEpoch() != s_hostFootEpoch) { Note("on-foot players cleared (" + (inMako ? std::string("a new world") : why) + ")"); s_hostFootMask = 0; }
        for (uint8_t s = 1; s < kMaxPlayers; ++s)
            if (((s_hostFootMask >> s) & 1u) && !net.IsSlotReady(s)) { s_hostFootMask &= ~(1u << s); Note("Player " + std::to_string(s + 1) + " on foot left the session"); SendState(); }
    }
    if (s_gunner != 0xFF) {
        if (!inMako) HostUnseat(why);
        else if (eb.WorldEpoch() != s_seatEpoch) HostUnseat("a new world");
        else if (!net.IsSlotReady(s_gunner)) HostUnseat("that player left the session");
        else if (now - s_lastAimMs > kFreeAfterMs) HostUnseat("no aim from that player for 10 s");
    }
    if (inMako && now - s_lastStateMs >= kStateEveryMs) { s_lastStateMs = now; SendState(); }
    else if (inMako && net.ConnectedClientCount() > 0 && now - s_vitSentMs >= kVitalsEveryMs) {
        // v0.21.275: a hit or a repair goes out within 250 ms (a change of 1% of the maximum or more), not only with the 1 s State
        UObject* beh = nullptr;
        float h, hm, sh;
        if (OurVehicle(&beh) && ReadVehicleVitals(beh, h, hm, sh) && hm > 0.0f &&
            (std::fabs(h - s_vitSentHealth) >= hm * 0.01f || std::fabs(sh - s_vitSentShields) >= std::max(1.0f, hm * 0.01f))) {
            s_lastStateMs = now;
            SendState();
        }
    }
    // v0.21.30: the turret's aim to the clients, 10 a second (op Aim, host -> clients; the gunner's own screen aims its own): the
    // gunner's aim while one sits and isn't paused, else our own view's centre 10000 units out
    if (inMako && net.ConnectedClientCount() > 0 && now - s_turretSendMs >= 100.0) {
        s_turretSendMs = now;
        FVector aimAt;
        bool have = false;
        if (s_gunner != 0xFF && !s_paused) { aimAt = s_aim; have = true; }
        else {
            FVector cam; FRotator r; float fov = 0;
            if (eb.GetCameraPOV(cam, r, fov)) {
                const double k = 6.283185307179586 / 65536.0, pi = r.Pitch * k, ya = r.Yaw * k;
                aimAt = cam + FVector(static_cast<float>(std::cos(pi) * std::cos(ya)), static_cast<float>(std::cos(pi) * std::sin(ya)), static_cast<float>(std::sin(pi))) * 10000.0f;
                have = true;
            }
        }
        if (have) {
            MakoGunnerPacket tp{};
            tp.op = MakoGunnerOp::Aim;
            tp.gunnerSlot = s_gunner;
            tp.aim[0] = aimAt.X; tp.aim[1] = aimAt.Y; tp.aim[2] = aimAt.Z;
            // v0.21.33 (the 17 Nov G7: "when the host has the turret, its fire doesn't show for the client"): the fire keys too (the
            // gunner's while one sits, else ours), so each other client's copy fires them for the look
            if (s_gunner != 0xFF && !s_paused) tp.fire = s_fire;
            else if (UObject* hpc = eb.PC()) {
                if (Field<uint8_t>(hpc, Controller_bFire)) tp.fire |= kMakoFireGun;
                if (Field<uint8_t>(hpc, BioPC_FireCannon)) tp.fire |= kMakoFireCannon;
            }
            net.Broadcast(CH_COMBAT, tp, false, s_gunner == 0xFF ? kSlotNone : s_gunner);
        }
    }
    if (s_gunner == 0xFF) { HostViewOff(); return; }
    const bool late = now - s_lastAimMs > kPauseAfterMs;
    if (late != s_paused) {
        s_paused = late;
        Note(late ? "no aim from Player " + std::to_string(s_gunner + 1) + " for 1 s: the guns are the host's until it comes back"
                  : "Player " + std::to_string(s_gunner + 1) + "'s aim is back: the gunner has the guns again");
        SendState();
    }
    if (s_paused) { HostViewOff(); return; }
    UObject* beh = nullptr;
    AActor* veh = OurVehicle(&beh);
    UObject* pc = eb.PC();
    FVector aim = s_aim;
    if (s_targetId) {   // the enemy the gunner aims at, where it is in our world now (its copy there lags ours)
        APawn* t = PortCombat::Get().PawnByNetId(s_targetId);
        if (t && eb.IsLiveObject(t) && !eb.IsPendingKill(t)) {
            aim = eb.Location(t);
            if (s_targetId != s_lastLoggedTarget) { s_lastLoggedTarget = s_targetId; Note("the gunner aims at " + eb.NameWithNumber(t) + " (id " + std::to_string(s_targetId) + ")"); }
        }
    }
    const FVector at = eb.Location(veh);
    const double dx = aim.X - at.X, dy = aim.Y - at.Y, dz = aim.Z - at.Z;
    FRotator g{};
    g.Pitch = RotUnits(std::atan2(dz, std::sqrt(dx * dx + dy * dy)));
    g.Yaw = RotUnits(std::atan2(dy, dx));
    g.Roll = 0;
    MakoSplit::g_gunner = g;
    MakoSplit::g_vehLoc = at;
    MakoSplit::g_aimPoint = aim;
    auto& wi = Field<TArray<uint8_t>>(beh, VehBehavior_WeaponInfo);
    for (int k = 0; k < 4; ++k)
        MakoSplit::g_weapons[k] = (wi.Data && k < wi.Count) ? *reinterpret_cast<UObject* const*>(wi.Data + static_cast<size_t>(k) * VehWeaponInfo_Stride + VehWeaponInfo_Weapon) : nullptr;
    MakoSplit::g_viewPc.store(pc);
    s_weSetView = true;
    MakoSplit::g_fireVeh = veh;
    MakoSplit::g_firePc = pc;
    MakoSplit::g_fireBits = s_fire;
    MakoSplit::g_fireMode = 1;
    // v0.21.2: the shots the gunner's fire made since the last send, to the gunner (at most every 50 ms)
    if (now - s_lastShotSendMs >= 50.0) {
        MakoGunnerPacket sp{};
        sp.op = MakoGunnerOp::Shot;
        sp.gunnerSlot = s_gunner;
        int total = 0;
        for (int k = 0; k < 4; ++k) {
            const int n = MakoSplit::g_shotsBy[k] - s_shotsSent[k];
            if (n <= 0) continue;
            s_shotsSent[k] = MakoSplit::g_shotsBy[k];
            sp.fire |= static_cast<uint8_t>(1u << k);
            total += n;
        }
        if (total > 0) {
            s_lastShotSendMs = now;
            sp.sequence = static_cast<uint32_t>(total);
            sp.aim[0] = MakoSplit::g_aimPoint.X; sp.aim[1] = MakoSplit::g_aimPoint.Y; sp.aim[2] = MakoSplit::g_aimPoint.Z;
            net.SendToSlot(s_gunner, CH_COMBAT, sp, false);
            if (++s_shotPackets == 1 || s_shotPackets % 100 == 0)
                Note("shots sent to the gunner: " + std::to_string(s_shotPackets) + " packets (weapon bits " + std::to_string(sp.fire) + ", " +
                     std::to_string(total) + " shots in this one)");
        }
    }
}

void HostPacket(uint8_t slot, const MakoGunnerPacket& p) {
    const double now = EngineBridge::NowMs();
    const std::string who = "Player " + std::to_string(slot + 1);
    if (p.op == MakoGunnerOp::Take) {
        std::string why;
        if (!HostInMako(&why)) { Note(who + " asks for the gun: refused (" + why + ")"); SendState(slot); return; }
        if (s_gunner != 0xFF && s_gunner != slot) { Note(who + " asks for the gun: Player " + std::to_string(s_gunner + 1) + " has it"); SendState(slot); return; }
        if (!NameIndex("GetPlayerViewPoint", MakoSplit::g_vpName) || !NameIndex("Tick", MakoSplit::g_tickName)) {
            Note(who + " asks for the gun: refused (the names GetPlayerViewPoint/Tick aren't in the pools)");
            SendState(slot);
            return;
        }
        if (!NameIndex("GetAdjustedAim", MakoSplit::g_adjAimName)) Note("the name GetAdjustedAim isn't in the pools: the shots keep the host's aim");
        if (s_gunner != slot) {
            s_gunner = slot;
            s_paused = false;
            s_lastAimMs = now;   // the 1 s starts now
            s_lastSeq = 0;
            s_aim = EngineBridge::Get().Location(OurVehicle());
            s_targetId = 0;
            s_fire = 0;
            s_aimPackets = 0;
            s_seatEpoch = EngineBridge::Get().WorldEpoch();
            MakoSplit::g_viewShots = 0;
            MakoSplit::g_fireTicks = 0;
            for (int k = 0; k < 4; ++k) { MakoSplit::g_shotsBy[k] = 0; s_shotsSent[k] = 0; }
            s_shotPackets = 0;
            Note(who + " takes the gun: the turret and the guns follow that player's aim and fire keys; the host drives");
        }
        SendState();
        s_lastStateMs = now;
    } else if (p.op == MakoGunnerOp::OnFoot) {   // v0.21.41 (G6)
        std::string why;
        if (!HostInMako(&why)) { Note(who + " asks to stay on foot: refused (" + why + ")"); SendState(slot); return; }
        if (s_gunner == slot) HostUnseat("its player got out on foot");
        if (!((s_hostFootMask >> slot) & 1u)) { s_hostFootMask |= 1u << slot; s_hostFootEpoch = EngineBridge::Get().WorldEpoch(); HostFootOut(slot); }
        if (s_hostFootEverEpoch != EngineBridge::Get().WorldEpoch()) { s_hostFootEverEpoch = EngineBridge::Get().WorldEpoch(); s_hostFootEver = 0; }
        s_hostFootEver |= 1u << slot;
        SendState();
    } else if (p.op == MakoGunnerOp::Board) {   // v0.21.41 (G6)
        if ((s_hostFootMask >> slot) & 1u) {
            s_hostFootMask &= ~(1u << slot);
            HostSquadEnter(who + " got back in");
        }
        SendState();
    } else if (p.op == MakoGunnerOp::Leave) {
        if (s_gunner == slot) HostUnseat("its key");
    } else if (p.op == MakoGunnerOp::Aim) {
        if (s_gunner != slot) return;
        if (s_lastSeq && static_cast<int32_t>(p.sequence - s_lastSeq) <= 0) return;
        if (!std::isfinite(p.aim[0]) || !std::isfinite(p.aim[1]) || !std::isfinite(p.aim[2])) return;
        s_lastSeq = p.sequence;
        s_lastAimMs = now;
        s_aim = FVector(p.aim[0], p.aim[1], p.aim[2]);
        s_targetId = p.targetNetId;
        s_fire = p.fire & (kMakoFireGun | kMakoFireCannon);
        ++s_aimPackets;
    }
}

// ---- client ----
void LookUnlock(bool unlock) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    if (!pc) { s_lookUnlocks = 0; return; }
    if (unlock) {
        for (int i = 0; i < 4; ++i) {   // the watch's lock is one count; more would be someone else's
            Parms::BoolReturn q{ 0 };
            if (!eb.Call(pc, "IsLookInputIgnored", "PlayerController", &q) || !q.ReturnValue) break;
            Parms::BoolParm p{ 0 };
            eb.Call(pc, "IgnoreLookInput", "PlayerController", &p);
            ++s_lookUnlocks;
        }
        Note("seated: our mouse turns the view (look input given back " + std::to_string(s_lookUnlocks) + "x)");
    } else {
        // the lock is given back only while our watch still holds it (a watch that ended took its count off already)
        const int back = eb.InputLockedByUs() ? s_lookUnlocks : 0;
        for (int i = 0; i < back; ++i) { Parms::BoolParm p{ 1 }; eb.Call(pc, "IgnoreLookInput", "PlayerController", &p); }
        Note("left the seat: look input locked again " + std::to_string(back) + "x");
        s_lookUnlocks = 0;
    }
}

void ClientSeat(bool seated, const char* why = "") {
    if (seated == s_seated) return;
    s_seated = seated;
    LookUnlock(seated);
    if (!seated) Note(std::string("we left the gun (") + why + "; " + std::to_string(s_sent) + " aim packets sent)");
    else s_sent = 0;
}

void NoteSeatKeyBinding() {
    if (s_bindNoted) return;
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    UObject* mgr = (pc && eb.IsA(pc, "BioPlayerController")) ? Field<UObject*>(pc, BioPC_GameModeManager) : nullptr;
    if (!mgr) return;
    auto& modes = Field<TArray<UObject*>>(mgr, GameModeManager_GameModes);
    UObject* mode = (modes.Data && modes.Count > 1) ? modes.Data[1] : nullptr;   // EGameModes 1 = Vehicle
    if (!mode) return;
    auto& binds = Field<TArray<uint8_t>>(mode, GameModeBase_Bindings);
    if (!binds.Data || binds.Count <= 0 || binds.Count > 2000) return;
    s_bindNoted = true;
    auto boundTo = [&](const std::string& key) {
        for (int i = 0; i < binds.Count; ++i) {
            const uint8_t* e = binds.Data + static_cast<size_t>(i) * KeyBind_PackedStride;
            if (eb.FNameToString(*reinterpret_cast<const FNameRaw*>(e + KeyBind_Name)) != key) continue;
            const FStringRaw& c = *reinterpret_cast<const FStringRaw*>(e);
            return (c.Count > 0 && c.Count <= 64 && c.Data) ? EngineBridge::FStringToUtf8(c) : std::string("?");
        }
        return std::string();
    };
    // v0.21.127 (G9, the 25 Nov session: "if clients get out with Q instead, the game becomes extremely buggy: block it"): the key
    // bound to SFXGameModeVehicle.TryExitVehicle (an exec function: it never reaches ProcessEvent), so a client's key-down is held back
    // v0.21.128 (me1-qa 001787: TryExitVehicle is the command of the aliases PC_VehicleExit / Console_VehicleExit, and Q is bound to
    // the alias): the aliases are the bindings whose command names TryExitVehicle, then the key is a letter or digit bound to one of
    // them (or to TryExitVehicle itself), in any game mode's bindings
    {
        auto lower = [](std::string s) { for (char& ch : s) ch = static_cast<char>(tolower(static_cast<unsigned char>(ch))); return s; };
        auto trim = [](std::string s) { while (!s.empty() && (s.back() == ' ' || s.back() == '"')) s.pop_back(); size_t i = 0; while (i < s.size() && (s[i] == ' ' || s[i] == '"')) ++i; return s.substr(i); };
        std::vector<std::string> targets = { "tryexitvehicle" };
        auto each = [&](auto fn) {
            for (int m = 0; modes.Data && m < std::min(modes.Count, 32); ++m) {
                UObject* md = modes.Data[m];
                if (!md || !eb.IsLiveObject(md)) continue;
                auto& bs = Field<TArray<uint8_t>>(md, GameModeBase_Bindings);
                for (int i = 0; bs.Data && i < bs.Count && i < 2000; ++i) {
                    const uint8_t* e = bs.Data + static_cast<size_t>(i) * KeyBind_PackedStride;
                    const FStringRaw& c = *reinterpret_cast<const FStringRaw*>(e);
                    if (!(c.Count > 0 && c.Count <= 64 && c.Data)) continue;
                    fn(eb.FNameToString(*reinterpret_cast<const FNameRaw*>(e + KeyBind_Name)), lower(trim(EngineBridge::FStringToUtf8(c))));
                }
            }
        };
        each([&](const std::string& name, const std::string& cmd) {
            if (cmd.find("tryexitvehicle") != std::string::npos && name.size() > 1) targets.push_back(lower(name));
        });
        std::string aliases;
        for (size_t k = 1; k < targets.size(); ++k) aliases += (aliases.empty() ? "" : ", ") + targets[k];
        each([&](const std::string& name, const std::string& cmd) {
            if (s_exitVk || name.size() != 1 || !((name[0] >= 'A' && name[0] <= 'Z') || (name[0] >= '0' && name[0] <= '9'))) return;
            for (const std::string& t : targets) if (cmd == t || cmd.find(t) != std::string::npos) { s_exitVk = static_cast<uint32_t>(name[0]); s_exitKeyName = name; return; }
        });
        s_exitTargets = targets;
        if (!s_exitVk) Note("no letter or digit key is bound to TryExitVehicle" + (aliases.empty() ? std::string() : " or its aliases (" + aliases + ")") + ": not blocked on clients");
    }
    if (s_exitVk) Note("the Vehicle mode's exit key is " + s_exitKeyName + ": held back on clients in the host's Mako (the on-foot key gets out)");
    std::string skipped;
    for (const char* k = kSeatKeyCandidates; *k; ++k) {
        const std::string name(1, *k);
        const std::string cmd = boundTo(name);
        if (!cmd.empty()) { skipped += " " + name + " (" + cmd + ")"; continue; }
        if (!s_seatKey) { s_seatKey = static_cast<uint32_t>(*k); s_seatKeyName = name; continue; }
        s_footKey = static_cast<uint32_t>(*k);   // v0.21.41: the next free one gets the player out on foot
        s_footKeyName = name;
        break;
    }
    if (!s_seatKey) { s_seatKey = 'H'; s_seatKeyName = "H"; skipped += "; every candidate is bound, H anyway"; }
    if (!s_footKey) { s_footKey = s_seatKey == 'J' ? 'L' : 'J'; s_footKeyName = std::string(1, static_cast<char>(s_footKey)); }
    Note("the on-foot key is " + s_footKeyName);
    Note("the seat key is " + s_seatKeyName + " (free in the game's Vehicle mode" + (skipped.empty() ? std::string(")") : "; bound there:" + skipped + ")"));
}

void SendAim(double now, AActor* veh) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    FVector camLoc; FRotator camRot; float fov = 70.0f;
    if (!pc || !eb.GetCameraPOV(camLoc, camRot, fov)) return;
    const double k = 3.14159265358979 / 32768.0;
    const double P = static_cast<int16_t>(camRot.Pitch & 0xFFFF) * k, Y = camRot.Yaw * k;
    const float fx = static_cast<float>(std::cos(P) * std::cos(Y)), fy = static_cast<float>(std::cos(P) * std::sin(Y)), fz = static_cast<float>(std::sin(P));
    MakoGunnerPacket p{};
    p.op = MakoGunnerOp::Aim;
    p.sequence = ++s_seq;
    Parms::ActorTrace t{};   // from our Mako copy, so it doesn't hit itself
    t.TraceStart = { camLoc.X, camLoc.Y, camLoc.Z };
    t.TraceEnd = { camLoc.X + fx * kAimReach, camLoc.Y + fy * kAimReach, camLoc.Z + fz * kAimReach };
    t.bTraceActors = 1;
    if (eb.Call(veh, "Trace", "Actor", &t) && t.ReturnValue) {
        p.aim[0] = t.HitLocation.X; p.aim[1] = t.HitLocation.Y; p.aim[2] = t.HitLocation.Z;
        AActor* hit = static_cast<AActor*>(t.ReturnValue);
        if (eb.IsA(hit, "Pawn") && !eb.IsA(hit, "BioVehicleBase")) p.targetNetId = PortCombat::Get().NetIdOf(static_cast<APawn*>(hit));
    } else {
        p.aim[0] = camLoc.X + fx * kNoHitDistance; p.aim[1] = camLoc.Y + fy * kNoHitDistance; p.aim[2] = camLoc.Z + fz * kNoHitDistance;
    }
    // our own fire keys (the game's FireCannon / bFire bindings still set them; our copy's Tick doesn't see them, the detour)
    if (Field<uint8_t>(pc, Controller_bFire)) p.fire |= kMakoFireGun;
    if (Field<uint8_t>(pc, BioPC_FireCannon)) p.fire |= kMakoFireCannon;
    if (now < s_probeFireUntilMs) p.fire |= s_probeFire;   // v0.21.3: the probe's held fire (QA: the watcher can't hold the right mouse)
    NetManager::Get().SendToHost(CH_TRANSFORM, p, false);
    ++s_sent;
    if (s_sent == 1 || s_sent % 300 == 0) {
        char b[200];
        snprintf(b, sizeof b, "aim %d sent: (%.0f, %.0f, %.0f)%s, fire %u", s_sent, p.aim[0], p.aim[1], p.aim[2],
                 p.targetNetId ? (" at enemy " + std::to_string(p.targetNetId)).c_str() : "", p.fire);
        Note(b);
    }
    s_lastAimSentMs = now;
}

void ClientShotsStop(double now);   // v0.21.2, below

// v0.21.41 (G6): back in our copy of the host's Mako: the squadmate we let go (PortSquad releases it now: the special section is
// on and we aren't on foot any more) is hidden and attached to our copy, as the host's SquadEnter put the host's back
void ClientFootBackIn(const char* why) {
    EngineBridge& eb = EngineBridge::Get();
    const bool was = s_footWant;
    s_footWant = false;
    s_footConfirmed = false;
    if (!was) return;
    Note(std::string("back in the Mako: ") + why);
    APawn* mine = PortSquad::Get().FindCompanion(PortSquad::Get().ClaimOf(NetManager::Get().MySlot()));
    APawn* mako = PortSquad::Get().LocalShepard();
    if (!mine || !eb.IsLiveObject(mine) || !mako || !eb.IsLiveObject(mako) || !eb.IsA(mako, "BioVehicleBase")) return;
    Parms::SetPhysics ph{ 0, {} };
    eb.Call(mine, "SetPhysics", "Actor", &ph);
    Field<uint32_t>(mine, Actor_CollideFlags) &= ~Actor_bCollideWorld;
    Parms::SetCollision c{ 0, 0, 0 };
    eb.Call(mine, "SetCollision", "Actor", &c);
    // v0.21.152 (me1-qa 001921: back in from ~2860 units away, our Wrex rode hidden at its on-foot spot, attached at that offset): moved
    // into our Mako first, as the host's SquadEnter puts the host's copy
    const FVector at = eb.Location(mako);
    Parms::SetLocation sl{ { at.X, at.Y, at.Z }, 0 };
    eb.Call(mine, "SetLocation", "Actor", &sl);
    Parms::SetBase b{};
    b.NewBase = mako;
    eb.Call(mine, "SetBase", "Actor", &b);
    Parms::SetHidden h{ 1 };
    eb.Call(mine, "SetHidden", "Actor", &h);
}

void ClientFootTick(double now, bool hostMako) {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    if (!hostMako) {   // the host's section ended: PortSquad's own flow (the host's exit) takes over
        if (s_footWant) { s_footWant = false; s_footConfirmed = false; Note("on foot: the host's Mako section ended"); }
        s_footKeyWas = s_footUseWas = false;
        return;
    }
    const uint8_t me = net.MySlot();
    if (!PortSquad::Get().ClaimOf(me)) return;   // no squadmate of ours to stand on foot
    NoteSeatKeyBinding();
    const bool keyDown = s_footKey && Gamepad::KeyDown(s_footKey);
    const bool keyPressed = keyDown && !s_footKeyWas;
    s_footKeyWas = keyDown;
    if (s_footWant && !s_footConfirmed && now - s_footAskMs > 5000.0) { s_footWant = false; Note("on foot: no answer from the host in 5 s"); }
    APawn* pawn = eb.PlayerPawn();
    const bool onFootNow = s_footWant && pawn && eb.IsLiveObject(pawn) && eb.IsA(pawn, "BioPawn") && !eb.IsA(pawn, "BioVehicleBase");
    bool board = false;
    if (onFootNow) {
        // the game's own Use on our copy of the Mako would enter it here (TryEnterVehicle, its Kismet): our copy is never a selection
        UObject* pc = eb.PC();
        UObject* sel = pc ? Field<UObject*>(pc, BioPC_PlayerSelection) : nullptr;
        AActor* mako = PortSquad::Get().LocalShepard();
        if (sel && eb.IsLiveObject(sel)) {
            AActor*& tgt = Field<AActor*>(sel, PlayerSelection_CurrentTarget);
            if (tgt && eb.IsLiveObject(tgt) && eb.IsA(tgt, "BioVehicleBase")) tgt = nullptr;
        }
        const uint32_t useKey = PortGame::DefaultUseKey();
        const bool useDown = useKey && Gamepad::KeyDown(useKey);
        const bool usePressed = useDown && !s_footUseWas;
        s_footUseWas = useDown;
        if (usePressed && mako && eb.IsLiveObject(mako)) {
            const float d = (eb.Location(pawn) - eb.Location(mako)).Size();
            if (d < 700.0f) board = true;
            else Note("Use on foot: the Mako is " + std::to_string(static_cast<int>(d)) + " units away (700 to get in)");
        }
    } else {
        s_footUseWas = false;
    }
    if (keyPressed) {
        if (s_footWant) board = true;
        else {
            if (s_seated || s_asked) {
                MakoGunnerPacket l{};
                l.op = MakoGunnerOp::Leave;
                net.SendToHost(CH_COMBAT, l, true);
                s_asked = false;
                if (s_seated) ClientSeat(false, "we got out on foot");
            }
            MakoGunnerPacket q{};
            q.op = MakoGunnerOp::OnFoot;
            net.SendToHost(CH_COMBAT, q, true);
            s_footWant = true;
            s_footConfirmed = false;
            s_footAskMs = now;
            Note("on-foot key: asking the host to let us out of the Mako");
            PortGame::ShowNotice("ON FOOT", "You get out and stay on foot while the host drives. Press Use beside the Mako, or " + s_footKeyName + ", to get back in.", 8000.0);
        }
    }
    if (board && s_footWant) {
        MakoGunnerPacket q{};
        q.op = MakoGunnerOp::Board;
        net.SendToHost(CH_COMBAT, q, true);
        Note("asking the host to let us back into the Mako");
        PortGame::ShowNotice("ON FOOT", "Getting back into the Mako...", 3000.0);
    }
}

bool OnFootLE1(uint8_t slot) {
    NetManager& net = NetManager::Get();
    if (net.IsHost()) {
        if (slot >= 32) return false;
        if ((s_hostFootMask >> slot) & 1u) return true;
        // v0.21.45: after the section, until a new world, still "on foot" for PortSquad (only its far-from-Shepard filter reads it then:
        // outside the section the puppet and want rules don't depend on it)
        return PortSquad::Get().HostSpecialMode() == 0 && s_hostFootEverEpoch == EngineBridge::Get().WorldEpoch() && ((s_hostFootEver >> slot) & 1u) != 0;
    }
    return net.IsClient() && slot == net.MySlot() && s_footWant;
}
const bool s_onFootRegistered = (PortGame::RegisterOnFootInSpecial(&OnFootLE1), true);

// v0.21.94 (G9, "the host's Mako shots aren't seen by a player on foot"): BioVehicleBase.Tick (SFXGame.txt #24635) starts and
// stops the guns' actives only while the vehicle is human-controlled, so on a client on foot (our pawn isn't the Mako) our copy
// of the host's Mako never fired the host's keys (v0.21.33's mode 3 works through our PC, i.e. only while we sit in it).
// v0.21.94 started the actives itself (AcquireActive, #1362). me1-qa 001697: a fresh active every tick (667 in 20 s), none of them
// the modal active a tick later, no shot aimed (the actives end at once without a player controller).
// v0.21.95, mode "ctl" (the default): while the host fires (and 1.5 s after, so the game's own Tick releases), our copy's
// Controller names our PlayerController, as when we sit in it; the detour's mode 3 then gives that Tick the host's fire bits
// (our own bits put back after it), the turret's view reads get the host's aim (g_viewPc, as v0.21.31's follow) and the shots go
// there (g_footAim). The Controller it had is put back after (only while the field still names our PC). Mode "acq" is v0.21.94's,
// one try a second per gun, with what became of the active logged. The look only: our damage reports are held.
int s_footMode = 1;              // 0 off, 1 ctl, 2 acq (the probe's `mako seat footfire off|ctl|acq`)
uint8_t s_footFiring = 0;        // acq: the actives we started (kMakoFireGun / kMakoFireCannon)
double s_footRetryMs[2] = {};
UObject* s_footLastActive[2] = {};
int s_footChecks = 0;
int s_footAcquired = 0, s_footReleased = 0, s_footFails = 0, s_footFireLogs = 0;
AActor* s_ctlCopy = nullptr;     // ctl: the copy whose Controller we set, and what it held
UObject* s_ctlOrig = nullptr;
bool s_ctlOn = false;
double s_ctlUntilMs = 0;
int s_ctlTicks = 0, s_ctlSpells = 0;

void FootNote(const std::string& s) { if (s_footFireLogs < 40 && ++s_footFireLogs) Note("on foot fire: " + s); }

void FootAimOff() {
    if (!MakoSplit::g_footAim) return;
    MakoSplit::g_footAim = false;
    for (auto& w : MakoSplit::g_weapons) w = nullptr;
}

void CtlOff(const char* why) {
    if (!s_ctlOn) return;
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    if (s_ctlCopy && eb.IsLiveObject(s_ctlCopy) && s_ctlCopy != eb.PlayerPawn()) {
        UObject*& c = Field<UObject*>(s_ctlCopy, Pawn_Controller);
        if (c == pc) c = (s_ctlOrig && eb.IsLiveObject(s_ctlOrig)) ? s_ctlOrig : nullptr;
    }
    if (MakoSplit::g_fireVeh == s_ctlCopy) { MakoSplit::g_fireMode = 0; MakoSplit::g_fireVeh = nullptr; MakoSplit::g_firePc = nullptr; }
    if (!s_clientViewSet && MakoSplit::g_viewPc.load() == pc) MakoSplit::g_viewPc.store(nullptr);
    FootNote(std::string("ctl off (") + why + "), " + std::to_string(s_ctlTicks) + " ticks fired");
    s_ctlOn = false;
    s_ctlCopy = nullptr;
    s_ctlOrig = nullptr;
}

void FootFireStop() {
    CtlOff("stop");
    s_footFiring = 0;
    FootAimOff();
}

void FootAimAt(EngineBridge& eb, AActor* copy, UObject* beh) {
    auto& wi = Field<TArray<uint8_t>>(beh, VehBehavior_WeaponInfo);
    for (int k = 0; k < 4; ++k)
        MakoSplit::g_weapons[k] = (wi.Data && k < wi.Count) ? *reinterpret_cast<UObject* const*>(wi.Data + static_cast<size_t>(k) * VehWeaponInfo_Stride + VehWeaponInfo_Weapon) : nullptr;
    MakoSplit::g_aimPoint = s_hostTurretAim;
    MakoSplit::g_footAim = true;
    // v0.21.96 (001699: "shots aimed" stayed 0 under ctl although the copy's modal active was its machine gun): the name was
    // looked up only in the host's gunner path, so on a client the detour never matched GetAdjustedAim (the shots kept our view)
    if (!NameIndex("GetAdjustedAim", MakoSplit::g_adjAimName)) FootNote("the name GetAdjustedAim isn't in the pools: the shots keep our view's aim");
    if (s_footMode == 1) {   // the turret's view reads (our PC is its controller now) get the host's aim
        const FVector at = eb.Location(copy);
        const double dx = s_hostTurretAim.X - at.X, dy = s_hostTurretAim.Y - at.Y, dz = s_hostTurretAim.Z - at.Z;
        FRotator g{};
        g.Pitch = RotUnits(std::atan2(dz, std::sqrt(dx * dx + dy * dy)));
        g.Yaw = RotUnits(std::atan2(dy, dx));
        MakoSplit::g_gunner = g;
        MakoSplit::g_vehLoc = at;
        if (NameIndex("GetPlayerViewPoint", MakoSplit::g_vpName)) MakoSplit::g_viewPc.store(eb.PC());
        return;
    }
    int lastTurret = -1;
    for (int i = 0; wi.Data && i < std::min(wi.Count, 8); ++i) {
        const int32_t turret = *reinterpret_cast<const int32_t*>(wi.Data + static_cast<size_t>(i) * VehWeaponInfo_Stride + VehWeaponInfo_TurretIndex);
        if (turret == lastTurret) continue;
        lastTurret = turret;
        Parms::TurretAimPoint p{};
        p.nTurretIndex = turret;
        p.vTargetLocation = { s_hostTurretAim.X, s_hostTurretAim.Y, s_hostTurretAim.Z };
        eb.Call(beh, "SetDesiredTurretAimPoint", "BioVehicleBehaviorBase", &p);
    }
}

std::string ObjName(EngineBridge& eb, UObject* o) { return o && eb.IsLiveObject(o) ? eb.NameWithNumber(o) : std::string("none"); }

void ClientFootFire(double now, bool hostMako, AActor* ourVeh) {
    EngineBridge& eb = EngineBridge::Get();
    AActor* copy = nullptr;
    UObject* beh = nullptr;
    if (hostMako && !ourVeh && s_footMode != 0 && eb.PC()) {
        AActor* m = PortSquad::Get().LocalShepard();
        if (m && eb.IsLiveObject(m) && eb.IsA(m, "BioVehicleBase")) {
            beh = Field<UObject*>(m, Vehicle_Behavior);
            if (beh && eb.IsLiveObject(beh)) copy = m;
        }
    }
    // the copy gone or ours again (we sit in it: the game's own Tick with our PC releases what's held, mode 2/3)
    if (!copy) {
        if (s_footFiring || MakoSplit::g_footAim || s_ctlOn) FootNote("stopped (no copy of the host's Mako to fire, or we are in it)");
        FootFireStop();
        return;
    }
    if (s_ctlOn && s_ctlCopy != copy) CtlOff("another copy");
    const bool fresh = s_hostTurretMs > 0 && now - s_hostTurretMs < 500.0;
    const uint8_t want = fresh ? static_cast<uint8_t>(s_hostTurretFire & (kMakoFireGun | kMakoFireCannon)) : 0;
    if (want) { FootAimAt(eb, copy, beh); PortCombat::Get().HoldReportsUntil(now + 3000.0); }

    if (s_footMode == 1) {
        s_footFiring = 0;
        if (want) s_ctlUntilMs = now + 1500.0;
        if (!s_ctlOn && want) {
            UObject*& c = Field<UObject*>(copy, Pawn_Controller);
            FootNote("ctl on: our copy " + eb.NameWithNumber(copy) + "'s controller was " + ObjName(eb, c) + ", now our PC for the host's fire");
            s_ctlCopy = copy;
            s_ctlOrig = c;
            c = eb.PC();
            s_ctlOn = true;
            s_ctlTicks = 0;
            ++s_ctlSpells;
        }
        if (s_ctlOn) {
            if (now > s_ctlUntilMs) { CtlOff("the host stopped 1.5 s ago"); FootAimOff(); return; }
            if (Field<UObject*>(copy, Pawn_Controller) != eb.PC()) {
                FootNote("ctl: the copy's controller changed by itself (" + ObjName(eb, Field<UObject*>(copy, Pawn_Controller)) + "); off");
                s_ctlOn = false;
                s_ctlCopy = nullptr;
                s_ctlOrig = nullptr;
                if (MakoSplit::g_fireVeh == copy) { MakoSplit::g_fireMode = 0; MakoSplit::g_fireVeh = nullptr; MakoSplit::g_firePc = nullptr; }
                return;
            }
            MakoSplit::g_fireVeh = copy;
            MakoSplit::g_firePc = eb.PC();
            MakoSplit::g_fireBits = want;
            MakoSplit::g_fireMode = 3;
            if (want) ++s_ctlTicks;
            if (want && s_footChecks < 6 && s_ctlTicks == 20) {
                ++s_footChecks;
                FootNote("ctl: after 20 ticks the copy's modal active is " + ObjName(eb, Field<UObject*>(beh, Behavior_CurrentModalActive)) +
                         ", shots aimed so far " + std::to_string(MakoSplit::g_viewShots));
            }
        }
        if (!want && !s_ctlOn) FootAimOff();
        return;
    }

    // mode 2, acq (v0.21.94's), one try a second per gun, with what became of the last active
    CtlOff("acq mode");
    UObject* act = Field<UObject*>(beh, Behavior_CurrentModalActive);
    const bool live = act && eb.IsLiveObject(act);
    const bool mg = live && eb.IsA(act, "BioActiveShootVehicleMachineGun");
    const bool cn = live && eb.IsA(act, "BioActiveShootVehicleCannon");
    struct Kind { int i; uint8_t bit; bool on; const char* cls; };
    const Kind kinds[2] = { { 0, kMakoFireGun, mg, "BioActiveShootVehicleMachineGun" }, { 1, kMakoFireCannon, cn, "BioActiveShootVehicleCannon" } };
    for (const Kind& k : kinds) {
        if (s_footLastActive[k.i] && s_footChecks < 12) {   // a tick after a start: is it alive, modal, found by SearchForActive?
            ++s_footChecks;
            UClass* cls = eb.FindClass(k.cls);
            Parms::SearchForActive sa{};
            sa.clsActive = cls;
            if (cls) eb.Call(beh, "SearchForActive", "BioActorBehavior", &sa);
            FootNote(std::string(k.cls) + " a tick after its start: live " + (eb.IsLiveObject(s_footLastActive[k.i]) ? "1" : "0") + ", modal active " +
                     ObjName(eb, act) + ", SearchForActive " + ObjName(eb, static_cast<UObject*>(sa.ReturnValue)) +
                     ", copy's controller " + ObjName(eb, Field<UObject*>(copy, Pawn_Controller)) + ", shots aimed " + std::to_string(MakoSplit::g_viewShots));
        }
        s_footLastActive[k.i] = nullptr;
        if ((want & k.bit) && !k.on) {
            if (now < s_footRetryMs[k.i]) continue;
            s_footRetryMs[k.i] = now + 1000.0;
            UClass* cls = eb.FindClass(k.cls);
            Parms::AcquireActive a{};
            a.clsActive = cls;
            a.bAutoStartActive = 1;
            const bool ok = cls && eb.Call(beh, "AcquireActive", "BioActorBehavior", &a) && a.ReturnValue;
            if (ok) {
                s_footFiring |= k.bit;
                ++s_footAcquired;
                s_footLastActive[k.i] = static_cast<UObject*>(a.ReturnValue);
                FootNote(std::string("acq: ") + k.cls + " started: " + ObjName(eb, s_footLastActive[k.i]));
            } else {
                ++s_footFails;
                FootNote(std::string(k.cls) + (cls ? " not started (AcquireActive gave none)" : " class not found"));
            }
        } else if (!(want & k.bit) && k.on && (s_footFiring & k.bit)) {
            UClass* cls = eb.FindClass(k.cls);
            Parms::ReleaseActiveByClass r{};
            r.oActiveToRelease = cls;
            if (cls) eb.Call(beh, "ReleaseActiveByClass", "BioActorBehavior", &r);
            s_footFiring &= static_cast<uint8_t>(~k.bit);
            ++s_footReleased;
            FootNote(std::string("acq: the host stops: ") + k.cls + " released");
        } else if (!(want & k.bit) && !k.on) {
            s_footFiring &= static_cast<uint8_t>(~k.bit);
        }
    }
    if (!want && !s_footFiring) FootAimOff();
}

void ClientTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    ClientFootTick(now, PortSquad::Get().HostSpecialMode() == 1);   // v0.21.41 (G6)
    UObject* vehBeh = nullptr;
    AActor* veh = OurVehicle(&vehBeh);
    (void)vehBeh;
    const bool hostMako = PortSquad::Get().HostSpecialMode() == 1;
    const bool usable = hostMako && veh && eb.PC();
    // v0.21.30/31: our copy's turret follows the host's turret aim (the gunner's or the host's), unless we are the gunner (our own
    // view aims ours) or the aim is older than 0.5 s. v0.21.31 (me1-qa 001468: SetDesiredTurretAimPoint was overwritten every tick,
    // our copy's turret follows our own view as the host's follows the host's): the turret's own GetPlayerViewPoint reads get the view
    // from our copy toward the host's aim point, through the gunner detour (EngineBridgeGame.cpp; the camera and HUD keep ours)
    {
        const bool follow = usable && !s_seated && s_hostTurretMs > 0 && now - s_hostTurretMs < 500.0;
        if (follow && (MakoSplit::g_vpName.load() != 0xFFFFFFFFu || NameIndex("GetPlayerViewPoint", MakoSplit::g_vpName))) {
            const FVector at = eb.Location(veh);
            const double dx = s_hostTurretAim.X - at.X, dy = s_hostTurretAim.Y - at.Y, dz = s_hostTurretAim.Z - at.Z;
            FRotator g{};
            g.Pitch = RotUnits(std::atan2(dz, std::sqrt(dx * dx + dy * dy)));
            g.Yaw = RotUnits(std::atan2(dy, dx));
            MakoSplit::g_gunner = g;
            MakoSplit::g_vehLoc = at;
            // v0.21.129 (G7, the 25 Nov session: "P2 sees P3's fire land at P2's mouse position instead of P3's"): the shots our
            // copy plays for the host's (or the gunner's) fire get that aim too (GetAdjustedAim on its weapons), not our view's
            MakoSplit::g_aimPoint = s_hostTurretAim;
            if (vehBeh) {
                auto& wi = Field<TArray<uint8_t>>(vehBeh, VehBehavior_WeaponInfo);
                for (int k = 0; k < 4; ++k)
                    MakoSplit::g_weapons[k] = (wi.Data && k < wi.Count) ? *reinterpret_cast<UObject* const*>(wi.Data + static_cast<size_t>(k) * VehWeaponInfo_Stride + VehWeaponInfo_Weapon) : nullptr;
            }
            NameIndex("GetAdjustedAim", MakoSplit::g_adjAimName);
            MakoSplit::g_viewPc.store(eb.PC());
            if (!s_clientViewSet) { s_clientViewSet = true; if (s_turretLogs < 6 && ++s_turretLogs) Note("our copy's turret follows the host's turret aim (its view reads get the host's aim)"); }
        } else if (s_clientViewSet) {
            s_clientViewSet = false;
            MakoSplit::g_viewPc.store(nullptr);
            if (s_turretLogs < 6 && ++s_turretLogs) Note("our copy's turret has its own view again");
        }
    }
    // our copy of the host's Mako never fires here (seated or not): its shots would hit our copies of the host's enemies
    if (usable) {
        MakoSplit::g_fireVeh = veh;
        MakoSplit::g_firePc = eb.PC();
        // v0.21.4 (me1-qa 001329: FlashLocationUpdated drew nothing on our copy; ME1's vehicle guns draw from their
        // BioActiveShootVehicle* actives): while we are the gunner (and the host has our aim), our copy fires our own keys too, so
        // our screen shows the real shots; its hits here are never reported (the host's shots are the damage)
        if (s_seated && !s_statePaused) {
            UObject* pc = eb.PC();
            uint8_t bits = 0;
            if (Field<uint8_t>(pc, Controller_bFire)) bits |= kMakoFireGun;
            if (Field<uint8_t>(pc, BioPC_FireCannon)) bits |= kMakoFireCannon;
            if (now < s_probeFireUntilMs) bits |= s_probeFire;
            MakoSplit::g_fireBits = bits;
            MakoSplit::g_fireMode = 3;
            PortCombat::Get().HoldReportsUntil(now + 3000.0);
            if (!s_ownFireNoted) { s_ownFireNoted = true; Note("seated: our copy of the Mako fires our own keys here too (the look; our game sends no damage reports)"); }
        } else if (s_hostTurretFire && s_hostTurretMs > 0 && now - s_hostTurretMs < 500.0) {
            // v0.21.33 (G7): the host's (or the gunner's) fire, on our copy for the look; its hits here are never reported
            MakoSplit::g_fireBits = s_hostTurretFire;
            MakoSplit::g_fireMode = 3;
            PortCombat::Get().HoldReportsUntil(now + 3000.0);
            if (!s_hostFireNoted) { s_hostFireNoted = true; Note("our copy of the Mako fires the host's fire keys here (the look; our game sends no damage reports)"); }
        } else {
            MakoSplit::g_fireMode = 2;
            if (!s_suppressNoted) { s_suppressNoted = true; Note("our copy of the host's Mako doesn't fire here; a gunner's fire keys go to the host"); }
        }
    } else if ((MakoSplit::g_fireMode == 2 || MakoSplit::g_fireMode == 3) && !s_ctlOn) {
        MakoSplit::g_fireMode = 0; MakoSplit::g_fireVeh = nullptr; MakoSplit::g_firePc = nullptr;
    }
    ClientFootFire(now, hostMako, veh);   // v0.21.94/95 (G9), after the block above (ctl's mode 3)
    if (!usable) {
        if (s_seated) ClientSeat(false, !hostMako ? "the host's Mako section ended" : "we have no Mako here");
        s_asked = false;
        s_stateGunner = 0xFF;
        s_keyWasDown = false;
        s_toggleRequest = false;
        return;
    }
    if (!NameIndex("Tick", MakoSplit::g_tickName)) return;
    NoteSeatKeyBinding();
    const bool down = s_seatKey && Gamepad::KeyDown(s_seatKey);
    const bool padDown = Gamepad::GameFocused() && PortPad::Down(kPadSeat);   // v0.21.2: Back + RB (the user's pick, DECISIONS 2683d765)
    const bool pressed = (down && !s_keyWasDown) || (padDown && !s_padWasDown) || s_toggleRequest;
    if (padDown && !s_padWasDown) Note("seat button Back + RB pressed");
    s_keyWasDown = down;
    s_padWasDown = padDown;
    s_toggleRequest = false;
    if (pressed) {
        MakoGunnerPacket p{};
        if (s_seated || s_asked) {
            p.op = MakoGunnerOp::Leave;
            s_asked = false;
            ClientSeat(false, "our seat key");
        } else {
            p.op = MakoGunnerOp::Take;
            s_asked = true;
            s_askedMs = now;
            Note("seat key: asking the host for the gun");
        }
        net.SendToHost(CH_COMBAT, p, true);
    }
    if (s_asked && now - s_askedMs > 5000.0) { s_asked = false; Note("no answer from the host for 5 s"); }
    if (s_seated && now - s_lastAimSentMs >= kAimEveryMs && now >= s_muteUntilMs) SendAim(now, veh);
    ClientShotsStop(now);
}

// v0.21.2 (DECISIONS 2683d765 item 2): the host's Mako fired for us; its effects play on our copy (Pawn.FlashLocationUpdated, as
// PortFx's replays: the effects path, Engine.txt #17848/#17852). While we play them, our game sends no damage reports: the shells'
// damage is the host's.
void ClientShot(const MakoGunnerPacket& p) {
    if (!s_seated) return;
    EngineBridge& eb = EngineBridge::Get();
    UObject* beh = nullptr;
    AActor* veh = OurVehicle(&beh);
    if (!veh || !beh || !std::isfinite(p.aim[0]) || !std::isfinite(p.aim[1]) || !std::isfinite(p.aim[2])) return;
    ++s_shotPacketsIn;
    PortCombat::Get().HoldReportsUntil(EngineBridge::NowMs() + 3000.0);
    auto& wi = Field<TArray<uint8_t>>(beh, VehBehavior_WeaponInfo);
    const int shots = std::clamp<int>(static_cast<int>(p.sequence), 1, 4);
    for (int k = 0; k < 4; ++k) {
        if (!(p.fire & (1u << k)) || !wi.Data || k >= wi.Count) continue;
        UObject* w = *reinterpret_cast<UObject* const*>(wi.Data + static_cast<size_t>(k) * VehWeaponInfo_Stride + VehWeaponInfo_Weapon);
        if (!w || !eb.IsLiveObject(w)) continue;
        Parms::FlashLocationUpdated f{ w, { p.aim[0], p.aim[1], p.aim[2] }, 1u };
        bool ok = true;
        for (int i = 0; i < shots && ok; ++i) { ok = eb.Call(veh, "FlashLocationUpdated", "Pawn", &f); if (ok) ++s_shotsPlayedTotal; }
        s_shotWeapons |= static_cast<uint8_t>(1u << k);
        if (++s_shotsPlayed <= 3 || s_shotsPlayed % 200 == 0)
            Note("the host's shots played on our Mako: " + std::to_string(shots) + " of " + eb.NameWithNumber(w) + " (weapon " + std::to_string(k) + ")" +
                 (ok ? "" : " - FlashLocationUpdated FAILED") + " (" + std::to_string(s_shotsPlayed) + " so far)");
    }
    s_shotsUntilMs = EngineBridge::NowMs() + 350.0;
}

void ClientShotsStop(double now) {
    if (!s_shotWeapons || now < s_shotsUntilMs) return;
    EngineBridge& eb = EngineBridge::Get();
    UObject* beh = nullptr;
    AActor* veh = OurVehicle(&beh);
    if (veh && beh) {
        auto& wi = Field<TArray<uint8_t>>(beh, VehBehavior_WeaponInfo);
        for (int k = 0; k < 4; ++k) {
            if (!(s_shotWeapons & (1u << k)) || !wi.Data || k >= wi.Count) continue;
            UObject* w = *reinterpret_cast<UObject* const*>(wi.Data + static_cast<size_t>(k) * VehWeaponInfo_Stride + VehWeaponInfo_Weapon);
            if (!w || !eb.IsLiveObject(w)) continue;
            Parms::FlashLocationUpdated f{ w, { 0.0f, 0.0f, 0.0f }, 1u };   // zero = WeaponStoppedFiring
            eb.Call(veh, "FlashLocationUpdated", "Pawn", &f);
        }
    }
    s_shotWeapons = 0;
}

double s_hostStateMs = 0;   // v0.20.136: the last seat state from the host (sent every second while it drives)
uint32_t s_hostStateFootMask = 0;   // v0.21.203
void ClientFootBackIn(const char* why);
void ClientState(const MakoGunnerPacket& p) {
    s_hostStateMs = EngineBridge::NowMs();
    s_hostStateFootMask = p.targetNetId;
    if ((p.fire & kMakoSeatVitals) && std::isfinite(p.aim[0]) && std::isfinite(p.aim[1]) && std::isfinite(p.aim[2]) && p.aim[1] > 0.0f) {   // v0.21.275
        s_hostMakoHealth = std::max(0.0f, std::min(p.aim[0], p.aim[1]));
        s_hostMakoHealthMax = p.aim[1];
        s_hostMakoShields = p.aim[2];
        s_hostMakoVitalsMs = s_hostStateMs;
    }
    const uint8_t me = NetManager::Get().MySlot();
    {   // v0.21.41 (G6): our on-foot bit
        const bool bit = me < 32 && ((p.targetNetId >> me) & 1u) != 0;
        if (s_footWant && bit && !s_footConfirmed) { s_footConfirmed = true; Note("the host has us on foot"); }
        else if (s_footWant && s_footConfirmed && !bit && PortSquad::Get().HostSpecialMode() == 1) ClientFootBackIn("the host has us back in the Mako");
    }
    const bool changed = p.gunnerSlot != s_stateGunner || ((p.fire & kMakoSeatPaused) != 0) != s_statePaused;
    s_stateGunner = p.gunnerSlot;
    s_statePaused = (p.fire & kMakoSeatPaused) != 0;
    if (changed)
        Note(p.gunnerSlot == 0xFF ? std::string("the host has the guns") :
             "Player " + std::to_string(p.gunnerSlot + 1) + " is the gunner" + (p.gunnerSlot == me ? " (us)" : "") + (s_statePaused ? ", paused" : ""));
    const bool mine = p.gunnerSlot == me;
    if (mine && !s_seated && (s_asked || changed)) { s_asked = false; ClientSeat(true); }
    else if (!mine && s_seated) ClientSeat(false, p.gunnerSlot == 0xFF ? "the host ended the seat" : "the host gave the gun to another player");
    else if (!mine && s_asked && p.gunnerSlot != 0xFF) { s_asked = false; Note("the gun is taken"); }
    else if (!mine && s_asked && changed) { /* a nobody state right after our ask: wait for the next */ }
}

std::string BannerLine() {
    if (s_footWant) return "You're on foot while the host drives. Press Use beside the Mako, or " + s_footKeyName + ", to get back in.";   // v0.21.41
    const std::string key = s_seatKeyName + " (pad: Back + RB)";
    if (s_seated) return s_statePaused ? "You're the Mako's gunner. Your aim isn't reaching the host; it has the guns for now. " + key + " leaves the gun."
                                       : "You're the Mako's gunner: the mouse aims, your fire keys shoot. " + key + " leaves the gun.";
    if (s_asked) return "Asking the host for the Mako's gun...";
    // v0.21.284 (me1-qa 003437: the host got in by 'probe mako enter', our pawn stayed on foot, and the banner offered H, which needs us
    // in our copy of the Mako (ClientTick's usable))
    if (!OurVehicle()) return "The host is driving the Mako. You're outside it, so its gun can't be taken from here.";
    if (s_stateGunner != 0xFF && s_stateGunner != NetManager::Get().MySlot())
        return "Player " + std::to_string(s_stateGunner + 1) + " is the Mako's gunner. You're watching.";
    return "You're watching. Press " + key + " to take the Mako's gun (the host keeps driving), or " + s_footKeyName + " to stay on foot.";
}

// v0.21.243 (me1-qa 002988/003033): the host in the Mako has the BioVehicleWheeled as its pawn, which has no BioEpicPawnBehavior,
// so Shepard's co-op HUD bars read empty on every screen; his numbers come from the Mako's Driver (AVehicle.Driver, SdkLayout)
APawn* VitalsPawn(APawn* hostPawn) {
    EngineBridge& eb = EngineBridge::Get();
    if (!hostPawn || !eb.IsA(hostPawn, "BioVehicleBase")) return hostPawn;
    APawn* d = Field<APawn*>(hostPawn, Vehicle_Driver);
    if (!d || d == hostPawn || !eb.IsLiveObject(d) || eb.IsPendingKill(d) || !eb.IsA(d, "BioPawn")) return hostPawn;
    return d;
}

const PortGame::SpecialSupport kSpecial{ &BannerLine, &VitalsPawn };
const bool s_specialRegistered = (PortGame::RegisterSpecialSupport(&kSpecial), true);

// v0.21.146: the pad's exit buttons (see s_padExitBinds). Block: every game mode's binding named XboxTypeS_* whose command names one of
// s_exitTargets gets FName None_<kPadBlockedNumber>. Unblock: each renamed one gets its name back, if its mode is still that live object,
// the index still holds our sentinel and the same command (a reload brings fresh modes from the config: nothing to put back then)
void PadExitBlock(bool block) {
    EngineBridge& eb = EngineBridge::Get();
    auto cmdOf = [](const uint8_t* e) {
        const FStringRaw& c = *reinterpret_cast<const FStringRaw*>(e);
        std::string s = (c.Count > 0 && c.Count <= 256 && c.Data) ? EngineBridge::FStringToUtf8(c) : std::string();
        for (char& ch : s) ch = static_cast<char>(tolower(static_cast<unsigned char>(ch)));
        return s;
    };
    if (!block) {
        int restored = 0, gone = 0;
        for (const PadExitBind& pb : s_padExitBinds) {
            bool ok = false;
            if (pb.mode && eb.IsLiveObject(pb.mode)) {
                auto& bs = Field<TArray<uint8_t>>(pb.mode, GameModeBase_Bindings);
                if (bs.Data && pb.index >= 0 && pb.index < bs.Count && bs.Count <= 2000) {
                    uint8_t* e = bs.Data + static_cast<size_t>(pb.index) * KeyBind_PackedStride;
                    FNameRaw& n = *reinterpret_cast<FNameRaw*>(e + KeyBind_Name);
                    if (n.Index == 0 && n.Number == kPadBlockedNumber && cmdOf(e) == pb.cmd) { n = pb.name; ok = true; }
                }
            }
            ok ? ++restored : ++gone;
        }
        if (!s_padExitBinds.empty())
            Note("the pad's exit button(s) work again (" + std::to_string(restored) + " binding(s) put back" + (gone ? ", " + std::to_string(gone) + " gone with their mode" : std::string()) + ")");
        s_padExitBinds.clear();
        // v0.21.148 (automation item 5): no binding may keep our sentinel once the ride is over (every mode, as the block searched)
        int left = 0;
        if (UObject* pc0 = eb.PC(); pc0 && eb.IsA(pc0, "BioPlayerController")) {
            if (UObject* mgr0 = Field<UObject*>(pc0, BioPC_GameModeManager)) {
                auto& modes0 = Field<TArray<UObject*>>(mgr0, GameModeManager_GameModes);
                for (int m = 0; modes0.Data && m < std::min(modes0.Count, 32); ++m) {
                    UObject* md = modes0.Data[m];
                    if (!md || !eb.IsLiveObject(md)) continue;
                    auto& bs = Field<TArray<uint8_t>>(md, GameModeBase_Bindings);
                    for (int i = 0; bs.Data && i < bs.Count && i < 2000; ++i) {
                        const FNameRaw& n = *reinterpret_cast<const FNameRaw*>(bs.Data + static_cast<size_t>(i) * KeyBind_PackedStride + KeyBind_Name);
                        if (n.Index == 0 && n.Number == kPadBlockedNumber) ++left;
                    }
                }
            }
        }
        COOP_EXPECT_MSG(left == 0, "E2246-1", std::to_string(left) + " pad binding(s) still held back after the ride");
        return;
    }
    if (!s_padExitBinds.empty() || s_exitTargets.empty()) return;
    UObject* pc = eb.PC();
    UObject* mgr = (pc && eb.IsA(pc, "BioPlayerController")) ? Field<UObject*>(pc, BioPC_GameModeManager) : nullptr;
    if (!mgr) return;
    auto& modes = Field<TArray<UObject*>>(mgr, GameModeManager_GameModes);
    std::string list;
    for (int m = 0; modes.Data && m < std::min(modes.Count, 32); ++m) {
        UObject* md = modes.Data[m];
        if (!md || !eb.IsLiveObject(md)) continue;
        auto& bs = Field<TArray<uint8_t>>(md, GameModeBase_Bindings);
        for (int i = 0; bs.Data && i < bs.Count && i < 2000; ++i) {
            uint8_t* e = bs.Data + static_cast<size_t>(i) * KeyBind_PackedStride;
            FNameRaw& n = *reinterpret_cast<FNameRaw*>(e + KeyBind_Name);
            const std::string key = eb.FNameToString(n);
            if (key.rfind("XboxTypeS_", 0) != 0) continue;
            const std::string cmd = cmdOf(e);
            if (cmd.empty()) continue;
            bool hit = false;
            for (const std::string& t : s_exitTargets) if (cmd.find(t) != std::string::npos) { hit = true; break; }
            if (!hit) continue;
            s_padExitBinds.push_back(PadExitBind{ md, i, n, key, cmd });
            n.Index = 0;
            n.Number = kPadBlockedNumber;
            list += (list.empty() ? "" : ", ") + key + " ('" + cmd + "', mode " + std::to_string(m) + ")";
        }
    }
    if (!s_padExitBinds.empty()) Note("the pad's exit button(s) held back while we ride the host's Mako: " + list);
    else Note("no pad button is bound to TryExitVehicle or its aliases: nothing to hold back on the pad");
}

void Register() {
    NetManager& net = NetManager::Get();
    net.RegisterHandler(PacketType::MakoGunner, [](uint8_t slot, const uint8_t* d, size_t n) {
        if (n != sizeof(MakoGunnerPacket)) return;
        MakoGunnerPacket p;
        memcpy(&p, d, sizeof(p));
        NetManager& nm = NetManager::Get();
        if (nm.IsHost()) {
            if (slot == 0 || slot >= kMaxPlayers || p.op == MakoGunnerOp::State) return;   // the slot is the connection's
            HostPacket(slot, p);
        } else if (nm.IsClient() && p.op == MakoGunnerOp::State) {
            ClientState(p);
        } else if (nm.IsClient() && p.op == MakoGunnerOp::Shot) {
            ClientShot(p);
        } else if (nm.IsClient() && p.op == MakoGunnerOp::Aim) {   // v0.21.30: the host's turret aim, for our copy
            if (std::isfinite(p.aim[0]) && std::isfinite(p.aim[1]) && std::isfinite(p.aim[2])) {
                s_hostTurretAim = FVector(p.aim[0], p.aim[1], p.aim[2]);
                s_hostTurretMs = EngineBridge::NowMs();
                s_hostTurretFire = p.fire;   // v0.21.33
            }
        }
    });
    Log("MakoGunner: the Mako gunner seat is on (a co-op player takes the host's Mako gun with its seat key)");
}

} // namespace

void Tick() {
    if (!s_registered) { s_registered = true; Register(); }
    NetManager& net = NetManager::Get();
    const double now = EngineBridge::NowMs();
    if (s_probeGod) {   // v0.21.9: the host's vehicle can't be damaged, its health kept full (a test tool)
        EngineBridge& eb = EngineBridge::Get();
        APawn* v = eb.PlayerPawn();
        if (v && eb.IsA(v, "Vehicle")) {
            Field<uint32_t>(v, Actor_CollideFlags) &= ~Actor_bCanBeDamaged;
            int32_t& h = Field<int32_t>(v, Pawn_HealthInt);
            const int32_t hm = Field<int32_t>(v, Pawn_HealthMaxInt);
            s_godHealth = std::max({ s_godHealth, h, hm });
            if (s_godHealth > 0) h = s_godHealth;
        }
    }
    {   // v0.21.127 (G9): a client in our copy of the host's Mako can't use the game's own exit key
        EngineBridge& eb = EngineBridge::Get();
        APawn* me = eb.PlayerPawn();
        // v0.21.146: the pad's exit buttons too (PadExitBlock), so the block no longer needs a keyboard exit key, only the bindings read
        const bool block = net.IsClient() && s_bindNoted && (s_exitVk || !s_exitTargets.empty()) && me && eb.IsLiveObject(me) && eb.IsA(me, "BioVehicleBase") && !PortGame::IsOwnVehicle(me);
        if (block != s_exitBlocked) {
            s_exitBlocked = block;
            if (s_exitVk) {
                Hooks::SetBlockedKeyDown(block ? s_exitVk : 0);
                Note(std::string(block ? "the game's exit key " + s_exitKeyName + " is held back (we ride the host's Mako; " + s_footKeyName + " gets out on foot)"
                                       : "the game's exit key " + s_exitKeyName + " works again"));
            }
            PadExitBlock(block);
        }
    }
    // v0.21.249 (me1-qa 003090, Therum on .247: a client with no claim watched from its copy of the host's Mako; a ridge Armature's
    // replayed GETH_SiegePulse hit that copy for real, so the client's own game destroyed it and showed CRITICAL MISSION FAILURE):
    // the host decides its Mako's health (the Mako HUD bars come from the host's vitals), so a client's copy of the host's Mako
    // can't be damaged here and keeps the most health it had, as the probe's `mako god` does for the host (v0.21.9/10)
    if (net.IsClient()) {
        EngineBridge& eb = EngineBridge::Get();
        static APawn* s_heldVeh = nullptr;
        static int32_t s_heldHealth = 0;
        APawn* v = PortSquad::Get().LocalShepard();
        if (v && eb.IsLiveObject(v) && !eb.IsPendingKill(v) && eb.IsA(v, "BioVehicleBase") && !PortGame::IsOwnVehicle(v)) {
            if (v != s_heldVeh) {
                s_heldVeh = v;
                s_heldHealth = 0;
                Note("our copy of the host's Mako (" + eb.NameWithNumber(v) + ") takes no damage here: the host's game decides its health");
            }
            Field<uint32_t>(v, Actor_CollideFlags) &= ~Actor_bCanBeDamaged;
            int32_t& h = Field<int32_t>(v, Pawn_HealthInt);
            s_heldHealth = std::max({ s_heldHealth, h, Field<int32_t>(v, Pawn_HealthMaxInt) });
            if (s_heldHealth > 0 && h < s_heldHealth) h = s_heldHealth;
            // v0.21.275 (me1-qa 003349: the client's Mako HUD showed the host's Mako untouched at half health and through a repair): the
            // HUD reads the behaviour's health and shields, which nothing here changed (the copy takes no damage). Our copy takes the
            // host's numbers (its share of the maximum, at least 1 so it never dies here; the host's game decides that)
            UObject* beh = Field<UObject*>(v, Vehicle_Behavior);
            float ch, cm, cs;
            if (s_hostMakoVitalsMs > 0 && now - s_hostMakoVitalsMs < kVitalsFreshMs && ReadVehicleVitals(beh, ch, cm, cs) && cm > 0.0f) {
                const float want = std::max(1.0f, s_hostMakoHealth / s_hostMakoHealthMax * cm);
                const bool healthMoved = std::fabs(ch - want) >= 1.0f;
                if (healthMoved) {
                    Parms::FloatParm sv{ want };
                    eb.Call(beh, "SetCurrentHealth", "BioEpicPawnBehavior", &sv);
                }
                UObject* sh = Field<UObject*>(beh, Behavior_Shield);
                UObject* at = sh && eb.IsLiveObject(sh) ? Field<UObject*>(sh, Shield_Attributes) : nullptr;
                const bool shieldMoved = s_hostMakoShields >= 0.0f && cs >= 0.0f && std::fabs(cs - s_hostMakoShields) >= 1.0f;
                if (shieldMoved && at && eb.IsLiveObject(at) && eb.IsA(at, "BioAttributesShield")) Field<float>(at, ShieldAttr_DamageCapacity) = s_hostMakoShields;
                if (healthMoved && eb.IsA(beh, "BioVehicleBehaviorBase")) {   // the wheels' damage look (native, SFXGame.txt #24532)
                    Parms::BoolReturn r{ 0 };
                    eb.Call(beh, "UpdateDamageModel", "BioVehicleBehaviorBase", &r);
                }
                if ((healthMoved && std::fabs(ch - want) >= cm * 0.1f) || (shieldMoved && s_vitalsLogs == 0)) {
                    if (s_vitalsLogs < 40) {
                        ++s_vitalsLogs;
                        char line[220];
                        snprintf(line, sizeof line, "our copy of the host's Mako takes the host's numbers: health %.0f -> %.0f of %.0f (host %.0f of %.0f), shields %.0f -> %.0f",
                                 ch, want, cm, s_hostMakoHealth, s_hostMakoHealthMax, cs, s_hostMakoShields);
                        Note(line);
                    }
                }
            }
        }
        // v0.21.250 put a 1-health floor and no damage on our Shepard copy in the Mako; me1-qa 003099 (D250-2): then even a claimed
        // client got CRITICAL MISSION FAILURE at the first pulse (on .249 it survived 26). Taken out again in v0.21.251; a client's
        // own failure screen is skipped instead (LE1 EngineBridgeGame ClientGameOverSkipped), which names the death behind it.
    }
    if (net.IsHost()) HostTick(now);
    else if (net.IsClient()) ClientTick(now);
    else {
        if (s_gunner != 0xFF) { s_gunner = 0xFF; HostViewOff(); }
        if (s_seated) ClientSeat(false);
        if (MakoSplit::g_fireMode == 2 || MakoSplit::g_fireMode == 3) { MakoSplit::g_fireMode = 0; MakoSplit::g_fireVeh = nullptr; MakoSplit::g_firePc = nullptr; }
        FootFireStop();
    }
}

void Probe(const std::string& arg) {
    std::istringstream in(arg);
    std::string what;
    in >> what;
    EngineBridge& eb = EngineBridge::Get();
    if (what == "toggle") { s_toggleRequest = true; Log("Probe: mako seat: the seat key's press, on the next tick"); return; }
    if (what == "fire") {   // v0.21.3 (me1-qa, 001321): a seated client's fire bits held: mako seat fire gun|cannon|both <s>
        std::string which; double secs = 2;
        in >> which >> secs;
        s_probeFire = which == "cannon" ? kMakoFireCannon : which == "both" ? static_cast<uint8_t>(kMakoFireGun | kMakoFireCannon) : kMakoFireGun;
        s_probeFireUntilMs = EngineBridge::NowMs() + std::max(0.0, std::min(secs, 30.0)) * 1000.0;
        Log("Probe: mako seat fire: fire bits " + std::to_string(s_probeFire) + " held for " + std::to_string(static_cast<int>(secs * 1000)) + " ms (sent with our aim while seated)");
        return;
    }
    if (what == "god") {   // v0.21.9: mako seat god on|off (our own vehicle: no damage, health kept full; back on at off)
        std::string v;
        in >> v;
        const bool was = s_probeGod;
        s_probeGod = v != "off";
        if (!was) s_godHealth = 0;
        APawn* p = eb.PlayerPawn();
        if (was && !s_probeGod && p && eb.IsA(p, "Vehicle")) Field<uint32_t>(p, Actor_CollideFlags) |= Actor_bCanBeDamaged;
        Log(std::string("Probe: mako seat god ") + (s_probeGod ? "on" : "off") + " (our pawn " + (p ? eb.NameWithNumber(p) : std::string("none")) +
            (p && eb.IsA(p, "Vehicle") ? ", a vehicle: health " + std::to_string(Field<int32_t>(p, Pawn_HealthInt)) + "/" + std::to_string(Field<int32_t>(p, Pawn_HealthMaxInt)) + ")" : ", not a vehicle yet: applied once it is)"));
        return;
    }
    if (what == "footfire") {   // v0.21.94/95 (G9): mako seat footfire [off|ctl|acq] (a client on foot: our copy fires the host's keys)
        std::string v;
        in >> v;
        if (v == "off") s_footMode = 0; else if (v == "ctl" || v == "on") s_footMode = 1; else if (v == "acq") s_footMode = 2;
        char fb[300];
        snprintf(fb, sizeof fb, "Probe: mako seat footfire %s: ctl %d (spells %d, ticks %d), acq firing %u started %d released %d failed %d, foot aim %d, shots aimed %d, host fire %u (%.0f ms old)",
                 s_footMode == 0 ? "off" : s_footMode == 1 ? "ctl" : "acq", s_ctlOn ? 1 : 0, s_ctlSpells, s_ctlTicks, s_footFiring, s_footAcquired, s_footReleased, s_footFails,
                 MakoSplit::g_footAim ? 1 : 0, MakoSplit::g_viewShots, s_hostTurretFire, s_hostTurretMs > 0 ? EngineBridge::NowMs() - s_hostTurretMs : -1.0);
        Log(fb);
        return;
    }
    if (what == "mute") {   // a client stops sending its aim for <s> seconds (the host's 1 s fallback)
        double secs = 3;
        in >> secs;
        s_muteUntilMs = EngineBridge::NowMs() + std::max(0.0, std::min(secs, 60.0)) * 1000.0;
        Log("Probe: mako seat mute: no aim sent for " + std::to_string(static_cast<int>(secs * 1000)) + " ms");
        return;
    }
    if (what == "look") {   // a client's view turn (the relay has no mouse): yaw/pitch in degrees added to our controller's rotation
        double yaw = 0, pitch = 0;
        in >> yaw >> pitch;
        UObject* pc = eb.PC();
        if (!pc) return;
        FRotator& r = Field<FRotator>(pc, Actor_Rotation);
        r.Yaw = (r.Yaw + static_cast<int32_t>(yaw * 65536.0 / 360.0)) & 0xFFFF;
        r.Pitch = (r.Pitch + static_cast<int32_t>(pitch * 65536.0 / 360.0)) & 0xFFFF;
        Log("Probe: mako seat look: our controller now (" + std::to_string(r.Pitch) + ", " + std::to_string(r.Yaw) + ")");
        return;
    }
    char b[300];
    snprintf(b, sizeof b, "Probe: mako seat: host gunner %d%s, aim packets %d, shots aimed %d, gunner fire ticks %d, fire mode %d; client: seated %d, asked %d, "
             "state gunner %d%s, aim sent %d, look unlocks %d; our pawn %s",
             s_gunner == 0xFF ? -1 : s_gunner + 1, s_paused ? " (paused)" : "", s_aimPackets, MakoSplit::g_viewShots, MakoSplit::g_fireTicks,
             MakoSplit::g_fireMode, s_seated ? 1 : 0, s_asked ? 1 : 0, s_stateGunner == 0xFF ? -1 : s_stateGunner + 1, s_statePaused ? " (paused)" : "",
             s_sent, s_lookUnlocks, OurVehicle() ? eb.NameWithNumber(OurVehicle()).c_str() : "no vehicle");
    Log(b);
    // v0.21.21 (me1-qa 001434: the gunner's copy of the Mako seemed ~3 s behind; no position to measure): the vehicle's place and
    // speed here (the host's and the client's logs share Runt's clock, so the two lines line up by time)
    if (AActor* v = OurVehicle()) {
        const FVector at = eb.Location(v), vel = eb.Velocity(v);
        char pb[160];
        snprintf(pb, sizeof pb, "Probe: mako seat pos: %s at (%.0f, %.0f, %.0f), speed %.0f u/s", eb.NameWithNumber(v).c_str(), at.X, at.Y, at.Z, vel.Size());
        std::string line = pb;
        // v0.21.23 (me1-qa 001443: the client's copy sat +370..+530 in X only, Y and Z exact): on a client, the host's newest
        // received position too, so the log shows whether the offset comes in the samples or is added here
        FVector rx;
        if (NetManager::Get().IsClient() && PortSquad::Get().RecentPosition(0, rx, 3000.0)) {
            char rb[96];
            snprintf(rb, sizeof rb, "; the host's newest sample (%.0f, %.0f, %.0f), ours minus it X %+.0f", rx.X, rx.Y, rx.Z, at.X - rx.X);
            line += rb;
        }
        // v0.21.28 (me1-qa 001459: the copy stood where we placed it, yet +550 in X from the host's sample): our last placement of it,
        // its target and where it stood right after, and how long ago
        if (g_vehLastPlaced == v && g_vehLastPlaceMs > 0) {
            char lb[200];
            snprintf(lb, sizeof lb, "; our last placement %.0f ms ago: for (%.0f, %.0f, %.0f), it stood at (%.0f, %.0f, %.0f) right after",
                     EngineBridge::NowMs() - g_vehLastPlaceMs, g_vehLastPlace.X, g_vehLastPlace.Y, g_vehLastPlace.Z, g_vehLastPlaceAt.X, g_vehLastPlaceAt.Y, g_vehLastPlaceAt.Z);
            line += lb;
        }
        Log(line);
    }
    // v0.21.3 (me1-qa 001321): the shots for the gunner, host and client side
    Log("Probe: mako seat shots: host sent " + std::to_string(s_shotPackets) + " packets (shots by weapon " + std::to_string(s_shotsSent[0]) + "/" +
        std::to_string(s_shotsSent[1]) + "/" + std::to_string(s_shotsSent[2]) + "/" + std::to_string(s_shotsSent[3]) + "); client got " +
        std::to_string(s_shotPacketsIn) + " packets, played " + std::to_string(s_shotsPlayedTotal) + " shots");
}

// v0.20.136: ms since the host last said it drives the Mako (1e9 = never)
uint32_t HostFootMask() { return s_hostStateFootMask; }
double MsSinceHostInMako() { return s_hostStateMs > 0 ? EngineBridge::NowMs() - s_hostStateMs : 1e9; }

} // namespace MakoGunnerLE1
} // namespace ME3Coop
