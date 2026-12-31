#pragma once
// v0.16.4 (ME1 port, Stage 0/1): the probe commands that answer the first questions of docs/RESEARCH_LE1.md in game,
// single PC, no network. Driven by Logs\ExtranetCoop_ME1.probe.txt (ProbeConsole -> GameLayer::RunProbeCommand). Every
// value comes from LE1's SdkLayout.hpp (SDK-sourced, unverified). The generic half (patterns, threads, nativeinfo,
// streaming...) duplicates ME2's Stage1Probe for now; it moves to Game/Common once both games' probes settle.

#include <cstdint>
#include <string>
#include <vector>

#include "EngineBridge.hpp"

namespace ME3Coop {

class Stage1Probe {
public:
    static Stage1Probe& Get();
    void Run(const std::string& line);   // game thread
    void Tick();                         // game thread, every PlayerTick
    APawn* FindPawn(const std::string& tagOrPlayer);   // v0.20.61: public for CoverLE1's probe
    double StormHoldUntilMs() const { return m_stormUntilMs; }   // v0.21.79: the sprint's key-up check honours `storm <s>`
    // v0.21.162 (me1-qa 002052/002054: `face kaidan 200` held the host's view on Kaidan for 60 s, through its `cover goto`s): ends a
    // `face` hold; returns whether one was running
    bool StopFaceHold() { const bool was = m_faceTarget && m_faceUntilMs > 0; m_faceTarget = nullptr; m_faceUntilMs = 0; return was; }

private:
    Stage1Probe() = default;
    void Globals();
    void NativeInfo(const std::string& ownerDotFunction);
    void DumpSquad();
    void Streaming(const std::string& filter);
    void Health(const std::string& tag);
    void SetPool(const std::string& args, bool shields);   // v0.21.200
    void Bones(const std::string& tag);                    // v0.21.226: where a pawn's body (its mesh's bones) is against the actor
    void PawnState(const std::string& tag);                // v0.21.337: hidden, collision, active, attached
    void Helmet(const std::string& arg);   // v0.21.148 (me1-qa, row I.2): helmet [on|off|toggle] [tag]
    void Teleport(float dist);
    void ConvInfo();
    void Reply(const std::string& args);   // v0.19.11 (overnight Track 4.2): reply <wheel position> [queue|select]
    void SaveInfo();
    void NewGame();       // v0.21.421
    void LoadRecent(const std::string& career);
    void SaveRecords(const std::string& career);
    // v0.16.5 (run 2)
    void SetAI(const std::string& tag, bool enable);
    void Powers(const std::string& tag);
    void Cast(const std::string& args);
    void TalentPoints(const std::string& args);   // v0.20.0
    void GrantXP(const std::string& args);   // v0.21.268
    void Gui(const std::string& args);       // v0.21.268
    void Plot(int id);
    void PlotScan();
    void Keybinds(const std::string& filter);
    // v0.16.6 (RESEARCH_LE1 B4: freezing a squadmate's AI)
    void AIInfo(const std::string& tag);
    void AIControl(const std::string& tag, const std::string& how);
    void WatchPawn(const std::string& args);
    // v0.16.7 (RESEARCH_LE1 B5: client-style possession)
    void Possess(const std::string& tag);
    void HandBack();
    void Leader(const std::string& tag);
    // v0.16.8 (Stage 1 run 4: WORKLIST_2026-10-17 §2/§4)
    std::vector<APawn*> SquadMembers();
    AActor* FindActor(const std::string& what, std::string* how);
    AActor* NearestHostileOrSpawn(std::string* how);
    void Goto(const std::string& args);
    void Fight();
    void Targetable(const std::string& args);
    void Protect(const std::string& args, bool invulnerable);
    void Unity(const std::string& args);
    APawn* m_castPawn = nullptr;
    bool m_convWatch = false;
    UObject* m_lastConv = nullptr;
    int32_t m_lastEntry = -99, m_lastSelected = -99, m_lastDelayed = -99;
    APawn* m_possessed = nullptr;
    AController* m_possessedAI = nullptr;
    APawn* m_watchPawn = nullptr;
    FVector m_watchFrom, m_watchShepFrom;
    double m_watchUntilMs = 0;
    uint64_t m_watchEpoch = 0;
    // v0.20.18 (000542): a goto spot with no floor under it (its level's collision not loaded) let Shepard fall ~75 s until
    // the kill-Z destroyed him; ME1 then never calls PlayerTick again. The goto watches for 30 s and puts the party back.
    std::vector<std::pair<APawn*, FVector>> m_gotoBack;
    FVector m_gotoDest;
    double m_gotoWatchUntilMs = 0;
    uint64_t m_gotoEpoch = 0;
    // v0.20.25 (000608): face <tag|name|nearest> [s]: our view (and pawn) turned at a target, held for a few seconds so a held
    // click lands (E44-1: a client's own hits; goto's yaw alone missed a hovering drone)
    void Face(const std::string& args);
    bool FaceOnce(bool log);
    AActor* m_faceTarget = nullptr;
    double m_faceUntilMs = 0;
    // v0.20.105 (D2, the Mako gunner seat): mako info | aim <x y z>|ahead <dist> [yaw deg]|<actor> [s] [turret] | aim off |
    // fire cannon|gun [s]: whether a turret aim point set every tick holds against the driver's own camera, and what fires
    void Mako(const std::string& args);
    void MakoTick(double now);
    AActor* MakoVehicle(UObject** behavior);
    FVector m_makoAim;
    AActor* m_makoAimActor = nullptr;
    int m_makoTurret = -1;                 // -1: every turret in m_aVehicleWeaponInfo
    double m_makoAimUntilMs = 0, m_makoAimLogMs = 0, m_makoFireUntilMs = 0;
    bool m_makoGod = false;   // v0.21.38: `mako god on|off`
    bool m_makoCannon = true;
    bool m_makoCtl = false;                // v0.20.106: aim ... ctl turns our controller's rotation at the point every tick
    bool m_makoSplit = false;              // v0.20.107: aim ... split: the gunner's rotation outside PlayerTick/UpdateCamera
    void MakoSplitOff(UObject* pc);
    bool m_makoView = false;               // v0.20.110: aim ... view: only the turret's and the cannon's view reads get the gunner's
    uint64_t m_makoEpoch = 0;
    uint64_t m_faceEpoch = 0;
    // v0.21.332: `gun <tag> [seconds]`: what any pawn's weapon does, the AI squadmates' too
    struct GunWatch { APawn* pawn = nullptr; double startMs = 0, untilMs = 0; uint64_t epoch = 0; int32_t lastCount = 0; float lastStart = 0; int shots = 0, lines = 0; std::string last; } m_gun;
    void Gun(const std::string& args);
    void GunTick(double now);
    bool m_faceCam = false;   // v0.21.331: `face cam:<target>`: aimed from the camera, not the eye
    // v0.20.26 (000612/000613: the watcher's held click never fired a possessed squadmate): fire [s] holds Controller.bFire
    void Fire(const std::string& args);
    double m_fireUntilMs = 0, m_fireStartMs = 0;
    bool m_fireMidLogged = false;
    // v0.20.33 (WORKLIST_2026-11-03 F2/F3 research): shepcopy [follow [s]|remove]: a spawned copy of our Shepard (a host body in
    // hubs?) that follows us 150 units to the side through ApplyPuppetTransform, the way the hub bodies move
    void ShepCopy(const std::string& args);
    void Station(const std::string& args);
    // v0.20.36 (ME1 QA: the watcher can't hold keys while the other copy takes screenshots): walk <s> [speed] [back] moves our pawn
    // along its facing (SetLocation + Velocity every tick), so a session's bodies and copies move with it
    void Walk(const std::string& args);
    void WalkTick(double now);
    double m_walkUntilMs = 0, m_walkLastMs = 0, m_walkSpeed = 0, m_walkNextLogMs = 0;
    int m_walkDir = 1;
    AActor* m_walkTarget = nullptr;   // v0.20.38: walk to <target>
    uint64_t m_walkTargetEpoch = 0;
    FVector m_walkFrom{};
    // v0.20.35 (F2): station <tag|name> [leave 1|2]
    // v0.20.43 (ME1 QA, F2: walk or slide from the logs): animwatch <tag|name|off> [s]: every 0.5 s the pawn's moved speed, Velocity,
    // Acceleration, physics, action station and its anim tree's weighted sequences and blend lists
    void AnimWatch(const std::string& args);
    void AnimWatchTick(double now);
    // v0.20.46 (000702): animtree <tag|name|hostbody> : the whole anim tree once, no weight pruning, with the Bio nodes' choices and the
    // behavior's move state (to compare a body we move with a pawn that really walks)
    void AnimTree(const std::string& args);
    APawn* m_animPawn = nullptr;
    uint64_t m_animEpoch = 0;
    double m_animUntilMs = 0, m_animNextMs = 0, m_animLastMs = 0;
    FVector m_animLast{};
    void ShepCopyTick(double now);
    void ShepLook(APawn* me, APawn* copy, bool fix);
    void ShepLight(APawn* me, APawn* copy, const std::string& opt);
    APawn* m_shepCopy = nullptr;
    uint64_t m_shepCopyEpoch = 0;
    double m_shepFollowUntilMs = 0, m_shepNextLogMs = 0;
    bool m_noPause = false;
    double m_stormUntilMs = 0;   // v0.21.32: probe `storm <s>` holds PC.bWantsToStorm (the relay holds W meanwhile)
    bool m_stormWas = false;
    uint64_t m_noPauseCleared = 0;
    double m_castCheckAtMs = 0;
    double m_replyCheckAtMs = 0;   // v0.19.11: convinfo 1.5 s after a reply
    UObject* m_castPower = nullptr;

    double m_threadsUntilMs = 0, m_threadsStartMs = 0;
    uint64_t m_threadsTicks = 0;
    bool m_pauseWatch = false;
    int m_lastPause = -1;
    double m_loadCheckAtMs = 0;
    uint64_t m_loadCheckEpoch = 0;
    std::string m_loadCheckWhat;
};

} // namespace ME3Coop
