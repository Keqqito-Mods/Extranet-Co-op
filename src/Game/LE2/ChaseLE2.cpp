#include "ChaseLE2.hpp"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

#include "Core/Log.hpp"
#include "EngineBridge.hpp"
#include "GameState.hpp"
#include "HammerLE2.hpp"
#include "Network/NetManager.hpp"
#include "PortGame.hpp"
#include "PortSave.hpp"
#include "PortScenes.hpp"
#include "PortSquad.hpp"
#include "PortWorld.hpp"
#include "SdkLayout.hpp"
#include "Util/Validation.hpp"

namespace ME3Coop {
namespace ChaseLE2 {

using namespace Sdk;

namespace {
#define CHASE_SEQ "BioD_Exp1Lvl2_100Carchase.TheWorld.PersistentLevel.Main_Sequence.Spectre_Car."
constexpr const char* kMove = CHASE_SEQ "SeqAct_Interp_1";   // moves the target (ME2 dump BioD_Exp1Lvl2_100Carchase #20817, 160.46 long)
constexpr const char* kTarget = "BioD_Exp1Lvl2_100Carchase.TheWorld.PersistentLevel.InterpActor_48";
// Client: ops of ours whose first input is off. Every fail (out of sight, a fail volume, a mine) goes through Fail's FailIN into the
// first; the end volume's touch into the second; the third is the test that counts 'LOSING TARGET' (100Volumes #299).
constexpr const char* kOff[3] = {
    CHASE_SEQ "Fail.BioSeqAct_InterruptAmbientConversation_0",
    CHASE_SEQ "End_Mission.SeqAct_ToggleHidden_0",
    "BioD_Exp1Lvl2_100Volumes.TheWorld.PersistentLevel.Main_Sequence.Test_Fail_on_Visiblity.SFXSeqAct_GetIsActorBeingRendered_0",
};
constexpr double kSendMs = 500.0;
constexpr float kDrift = 0.75f;           // seconds of the matinee (about 1.5 s of play at its slowest)
constexpr float kFarOff = 40000.0f;       // ours this far from the host's copy...
constexpr float kFarBehind = 25000.0f;    // ...and this much farther from the target than the host's: put beside it after kFarMs
constexpr double kFarMs = 4000.0;
// v0.21.205 (me2-qa 003820): the level's variable the target's speed is read from. Its own loop isn't running after the level was loaded again.
constexpr const char* kRate = CHASE_SEQ "SeqVar_Float_13";
// The chase's levels stay loaded only inside BioD_Exp1Lvl2's BioTriggerStream_3 (x -261300..264000, y -117800..264300), and our own fail
// volumes no longer stop us (kOff): a player about to leave is put beside the host. The floor is 100Volumes' BioTriggerVolume_12 (z 10500).
constexpr float kMinX = -255300.0f, kMaxX = 258000.0f, kMinY = -111800.0f, kMaxY = 258300.0f, kMinZ = 11500.0f;
bool InArea(const FVector& l) { return l.X > kMinX && l.X < kMaxX && l.Y > kMinY && l.Y < kMaxY && l.Z > kMinZ; }

UObject* s_move = nullptr;
UObject* s_target = nullptr;
UObject* s_rate = nullptr;
double s_backMs = 0;                      // when we may be put back into the area again
UObject* s_off[3] = {};
bool s_offOurs[3] = {};                   // we switched it off (the level had it on)
uint64_t s_epoch = 0;
double s_findMs = 0, s_sendMs = 0, s_applyMs = 0, s_startMs = 0;
uint64_t s_seenEpoch = 0;                 // the world in which the chase ran
bool s_asked = false;                     // the save after the chase: asked for (host), waited for (client)
double s_noticeMs = 0;       // the client's waiting notice: when to show it again (0 = not up)
double s_footMs = 0;         // since when the host's section is over in this world
double s_pastMs = 0, s_farMs = 0, s_goodMs = 0, s_sectionMs = 0;
bool s_waitLogged = false;
int s_logs = 0;
struct { float pos = 0, rate = 1; double atMs = 0; } s_host;   // client: the host's word

uint32_t MoveHash() { static const uint32_t h = Fnv1a32(kMove); return h; }

bool OnMap() {
    std::string m = EngineBridge::Get().MapName();
    for (char& c : m) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return m == "biop_exp1lvl2";
}
bool Still(UObject* o, const char* path) {   // never by its address alone: the level can go and another object take the address
    EngineBridge& eb = EngineBridge::Get();
    return o && eb.IsLiveObject(o) && !eb.IsPendingKill(o) && eb.FullPath(o, 12) == path;
}
void Find(double now, bool search) {
    if (now < s_findMs) return;
    s_findMs = now + 1000.0;
    EngineBridge& eb = EngineBridge::Get();
    const bool client = NetManager::Get().IsClient();
    if (!Still(s_move, kMove)) s_move = nullptr;
    if (!Still(s_target, kTarget)) s_target = nullptr;
    if (!Still(s_rate, kRate)) s_rate = nullptr;
    bool all = s_move && s_target && s_rate;
    for (int i = 0; i < 3; ++i) {
        if (!Still(s_off[i], kOff[i])) { s_off[i] = nullptr; s_offOurs[i] = false; }
        if (client && !s_off[i]) all = false;
    }
    if (all || !search) return;
    s_findMs = now + 2000.0;
    static const char* const kNames[6] = { "SeqAct_Interp_1", "InterpActor_48", "BioSeqAct_InterruptAmbientConversation_0", "SeqAct_ToggleHidden_0",
                                           "SFXSeqAct_GetIsActorBeingRendered_0", "SeqVar_Float_13" };
    const char* const paths[6] = { kMove, kTarget, kOff[0], kOff[1], kOff[2], kRate };
    UObject** const slots[6] = { &s_move, &s_target, &s_off[0], &s_off[1], &s_off[2], &s_rate };
    UClass* const classes[6] = { eb.FindClass("SeqAct_Interp"), eb.FindClass("InterpActor"), eb.FindClass("BioSeqAct_InterruptAmbientConversation"),
                                 eb.FindClass("SeqAct_ToggleHidden"), eb.FindClass("SFXSeqAct_GetIsActorBeingRendered"), eb.FindClass("SeqVar_Float") };
    TArray<UObject*>* objs = eb.GObjects();
    for (int i = 0; objs && objs->Data && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o) continue;
        for (int k = 0; k < 6; ++k) {
            if (*slots[k] || !classes[k] || !eb.IsA(o, classes[k])) continue;
            if (eb.NameWithNumber(o) == kNames[k] && !eb.IsPendingKill(o) && eb.FullPath(o, 12) == paths[k]) *slots[k] = o;
        }
    }
}

// client: the first input link of our own fail, end and visibility ops: off while we are in the host's session, back on after it
void SwitchOwn(bool off) {
    std::string done;
    for (int i = 0; i < 3; ++i) {
        if (!s_off[i] || !EngineBridge::Get().IsLiveObject(s_off[i])) continue;
        auto& ins = Field<TArray<uint8_t>>(s_off[i], SeqOp_InputLinks);
        if (!ins.Data || ins.Count < 1) continue;
        uint32_t& f = Field<uint32_t>(ins.Data, SeqInputLink_Flags);
        if (off && !(f & SeqInputLink_bDisabled)) { f |= SeqInputLink_bDisabled; if (!s_offOurs[i]) done += std::string(" ") + std::string(kOff[i]).substr(std::string(kOff[i]).rfind('.') + 1); s_offOurs[i] = true; }
        else if (!off && s_offOurs[i]) { f &= ~SeqInputLink_bDisabled; s_offOurs[i] = false; done += std::string(" ") + std::string(kOff[i]).substr(std::string(kOff[i]).rfind('.') + 1); }
    }
    if (!done.empty()) Log(std::string("ChaseLE2: our own chase ") + (off ? "can't fail or end any more (the host's decides):" : "is the level's again:") + done);
}

void HostSend(double now) {
    if (!s_move || now < s_sendMs) return;
    s_sendMs = now + kSendMs;
    if (NetManager::Get().ConnectedClientCount() < 1 || !EngineBridge::Get().IsLiveObject(s_move)) return;
    if (!(Field<uint32_t>(s_move, Interp_Flags170) & 1u)) return;   // bIsPlaying
    KismetOpSeekPacket p{};
    p.opPathHash = MoveHash();
    p.position = Field<float>(s_move, Interp_Position);
    p.playRate = Field<float>(s_move, Interp_PlayRate);
    if (!std::isfinite(p.position) || !std::isfinite(p.playRate)) return;
    NetManager::Get().Broadcast(CH_WORLD, p, true);
}

void ClientFollow(double now) {
    if (!s_move || now < s_applyMs || s_host.atMs <= 0 || now - s_host.atMs > 1500.0) return;
    s_applyMs = now + 250.0;
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.IsLiveObject(s_move)) return;
    const float want = s_host.pos + s_host.rate * static_cast<float>((now - s_host.atMs) / 1000.0);
    const float is = Field<float>(s_move, Interp_Position);
    char b[220];
    if (!(Field<uint32_t>(s_move, Interp_Flags170) & 1u)) {
        if (now < s_startMs) return;
        s_startMs = now + 3000.0;
        Parms::ForceActivateInput in{ 0 };
        const bool ok = eb.Call(s_move, "ForceActivateInput", "SequenceOp", &in);
        if (s_logs++ < 60) { std::snprintf(b, sizeof b, "ChaseLE2: our target stood still at %.2f while the host's flies at %.2f: started %s", is, want, ok ? "OK" : "FAILED"); Log(b); }
        return;
    }
    if (s_host.rate > 0.05f) {   // v0.21.205: the host's speed too (003820: 1.40 here against the host's 0.50, pulled back every second)
        Field<float>(s_move, Interp_PlayRate) = s_host.rate;
        if (s_rate && eb.IsLiveObject(s_rate)) Field<float>(s_rate, SeqVarFloat_FloatValue) = s_host.rate;
    }
    if (std::fabs(want - is) < kDrift || want > 159.0f) return;
    Parms::InterpSetPosition sp{ want, 1u };   // a jump: no events on the way
    const bool ok = eb.Call(s_move, "SetPosition", "SeqAct_Interp", &sp);
    if (s_logs++ < 60) {
        std::snprintf(b, sizeof b, "ChaseLE2: our target was at %.2f of its way, the host's at %.2f: moved there %s, now %.2f", is, want, ok ? "OK" : "FAILED", Field<float>(s_move, Interp_Position));
        Log(b);
    }
}

void ClientCatchUp(double now) {
    APawn* own = HammerLE2::OwnDriven();
    APawn* host = HammerLE2::HostCopy();
    EngineBridge& eb = EngineBridge::Get();
    if (own && host && now >= s_backMs && !InArea(eb.Location(own)) && InArea(eb.Location(host))) {   // v0.21.205: needs no target (the level may be gone)
        s_backMs = now + 2000.0;
        s_farMs = 0;
        const FVector l = eb.Location(own);
        const bool ok = HammerLE2::MoveBeside(own, host, 1200.0f);
        char b[200];
        std::snprintf(b, sizeof b, "ChaseLE2: our taxi was leaving the chase's area at (%.0f %.0f %.0f): put beside the host's %s", l.X, l.Y, l.Z, ok ? "OK" : "FAILED");
        Log(b);
        GameState::Get().SetStatus("You were leaving the car chase: your car is beside the host's again.");
        return;
    }
    if (!own || !host || !s_target || !eb.IsLiveObject(s_target)) { s_farMs = 0; return; }
    const FVector o = eb.Location(own), h = eb.Location(host), t = eb.Location(static_cast<AActor*>(s_target));
    if ((o - h).Size() < kFarOff || (o - t).Size() < (h - t).Size() + kFarBehind) { s_farMs = 0; return; }
    if (s_farMs <= 0) { s_farMs = now; return; }
    if (now - s_farMs < kFarMs) return;
    s_farMs = 0;
    const bool ok = HammerLE2::MoveBeside(own, host, 1200.0f);
    char b[200];
    std::snprintf(b, sizeof b, "ChaseLE2: our taxi was %.0f units from the host's, behind it: put beside it %s, now %.0f away", (o - h).Size(), ok ? "OK" : "FAILED", (eb.Location(own) - eb.Location(host)).Size());
    Log(b);
    GameState::Get().SetStatus("You fell far behind: your car is beside the host's again.");
}

// v0.21.204 (me2-qa 003810): a client took the host's first restart for the end. PortSquad's HostInMission is true through the whole chase
// (the host lists Liara, whose body sits in the chase car). The level's own state SS_Hotel tells: off through 8 restarts, on at each end
// (003772, 003777, 003810).
// The host is past the chase: its squad is back (the level gives it at the crash scene). The host makes a save for the clients once its game
// has settled there, unless one went out by itself (the level's AutoSave at the hotel does, 003777); a client waits for that save and
// loads it. Not after a restart: the squad stays stored then.
void After(double now) {
    NetManager& net = NetManager::Get();
    EngineBridge& eb = EngineBridge::Get();
    // Until our world changes we stand at the chase's start. v0.21.205 (me2-qa 003817): not over a scene we see ourselves, and a neutral word
    // before the end is known (SS_Hotel comes 12-13 s after the drive; a restart gives the taxi back within about 2 s).
    if (net.IsClient() && s_seenEpoch != 0 && s_seenEpoch == eb.WorldEpoch()) {
        if (s_footMs <= 0) s_footMs = now;
        const int mode = eb.CurrentGameMode();
        if (PortGame::IsCinematicMode(mode) || PortGame::IsConversationMode(mode)) {
            if (s_noticeMs > 0) { s_noticeMs = 0; PortGame::ShowNotice("", "", 0); }
        } else if (now >= s_noticeMs && (s_asked || (now - s_footMs >= 4000.0 && now - s_footMs < 60000.0))) {
            s_noticeMs = now + 2000.0;
            PortGame::ShowNotice("HOST", s_asked ? "The host finished the car chase: you follow in a moment" : "Waiting for the host...", 3000.0);
        }
    }
    if (s_asked || s_seenEpoch == 0 || s_seenEpoch != eb.WorldEpoch()) { s_pastMs = 0; return; }
    const bool past = net.IsClient() ? PortWorld::Get().HostStreamStateOn("SS_Hotel")
                                     : eb.InMission() && !PortGame::IsCinematicMode(eb.CurrentGameMode()) && !PortGame::IsConversationMode(eb.CurrentGameMode());
    if (!past) { s_pastMs = 0; return; }
    if (s_pastMs <= 0) { s_pastMs = now; return; }
    if (now - s_pastMs < (net.IsClient() ? 1500.0 : 6000.0)) return;
    s_asked = true;
    if (net.IsClient()) {
        Log("ChaseLE2: the host is past the car chase; its next save brings us to it");
        PortSave::Get().AwaitHostSave("the end of the car chase", false);
        GameState::Get().SetStatus("The host finished the car chase. Your game follows it as soon as the host's game saves.");
    } else if (net.ConnectedClientCount() > 0) {
        if (now - PortSave::Get().LastAnnouncedMs() < now - s_pastMs + 3000.0) Log("ChaseLE2: past the car chase; our game saved here already, the clients follow with it");
        else PortSave::Get().HostRequestSave("the end of the car chase");
    }
}

void Reset() {
    s_move = s_target = s_rate = nullptr;
    s_backMs = 0;
    for (int i = 0; i < 3; ++i) { s_off[i] = nullptr; s_offOurs[i] = false; }
    s_findMs = 0; s_seenEpoch = 0; s_asked = false; s_pastMs = s_farMs = s_goodMs = s_sectionMs = 0; s_logs = 0; s_host.atMs = 0;
    s_waitLogged = false;
}
} // namespace

void Tick(double now) {
    static bool s_registered = false;
    NetManager& net = NetManager::Get();
    if (!s_registered) {
        s_registered = true;
        net.RegisterHandler(PacketType::KismetOpSeek, [](uint8_t, const uint8_t* d, size_t) {
            if (!NetManager::Get().IsClient()) return;
            KismetOpSeekPacket p; memcpy(&p, d, sizeof(p));
            if (p.opPathHash != MoveHash()) { PortScenes::Get().HandleScenePace(p); return; }   // v0.21.270: another cutscene's
            if (!std::isfinite(p.position) || p.position < 0.0f || p.position > 3600.0f) return;
            if (!std::isfinite(p.playRate) || p.playRate < 0.0f || p.playRate > 10.0f) p.playRate = 1.0f;
            s_host.pos = p.position; s_host.rate = p.playRate; s_host.atMs = EngineBridge::NowMs();
        });
    }
    EngineBridge& eb = EngineBridge::Get();
    if (eb.WorldEpoch() != s_epoch) { s_epoch = eb.WorldEpoch(); s_noticeMs = 0; s_footMs = 0; Reset(); }
    if (!OnMap() || !eb.WorldSettled()) return;
    if (!net.IsActive()) { SwitchOwn(false); return; }
    const bool section = PortSquad::Get().HostSpecialMode() != 0;
    Find(now, section);
    if (section && s_move) s_seenEpoch = eb.WorldEpoch();
    if (!section) { s_sectionMs = 0; s_goodMs = 0; s_farMs = 0; }
    else if (s_sectionMs <= 0) { s_sectionMs = now; s_waitLogged = false; }
    if (net.IsClient()) {
        SwitchOwn(true);
        ClientFollow(now);
        if (section) ClientCatchUp(now);
    } else if (section) HostSend(now);
    if (!section) After(now); else { s_pastMs = 0; s_footMs = 0; }
}

bool TaxiMayStart(APawn* hostCopy, double now) {
    if (!OnMap() || !s_move || !hostCopy) return true;
    // 003772 13:11:27.6: at the host's restart ours was made beside our copy of the host's car where that had failed, 90,000 units off
    TransformSample s;
    EngineBridge& eb = EngineBridge::Get();
    const bool there = PortSquad::Get().RemoteSample(0, now, s) && (s.flags & MovementFlags::HostVehicle) &&
                       (eb.Location(hostCopy) - FVector(s.pos[0], s.pos[1], s.pos[2])).Size() < 1500.0f;
    if (!there) s_goodMs = 0;
    else if (s_goodMs <= 0) s_goodMs = now;
    const bool late = s_sectionMs > 0 && now - s_sectionMs > 10000.0;
    if (!(s_goodMs > 0 && now - s_goodMs >= 1000.0) && !late) {
        if (!s_waitLogged) { s_waitLogged = true; Log("ChaseLE2: our taxi waits until our copy of the host's stands where the host's does"); }
        return false;
    }
    if (APawn* p = eb.PlayerPawn(); p && p != hostCopy && !eb.IsA(p, "Vehicle") && (eb.Location(p) - eb.Location(hostCopy)).Size() > 3000.0f)
        HammerLE2::PlaceBeside(p, hostCopy, 450.0f);
    return true;
}

} // namespace ChaseLE2
} // namespace ME3Coop
