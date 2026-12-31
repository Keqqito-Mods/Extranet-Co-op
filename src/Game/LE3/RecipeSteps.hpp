#pragma once
// RecipeSteps (v0.21.24, automation plan item 3; me3-qa's list of 3 Dec): ME3 probe steps that act and wait the way a person
// plays, each ending in one standard log line a recipe waits on with the shared `waitfor log <text> <s> [orstop]`:
//   waitstate <cond> [<cond>...] <seconds>   STATE OK <conds> after <s> s | STATE TIMEOUT <conds> after <s> s: <what failed>
//       conds: map=<part of the map name>  mission=0|1  settled  conv=none|open  scene=none|any  cinematic=0|1  mode=<game mode>
//              control=ours (our pawn, no conversation/scene/cinematic/lock, game mode 0)  possessed=0|1
//              level=<package>:visible|loaded|unloaded  peers=<connected clients, host> | joined (client)
//   goto <target|x,y,z>[;<target|x,y,z>...] [radius 150] [seconds 120]   GOTO ARRIVED | BLOCKED | TIMEOUT | STOPPED <targets> ...
//       v0.21.25: several legs walked in order (GOTO LEG <leg> reached between them); a target the path network doesn't reach
//       (e.g. in a level loaded but not yet visible) is walked toward the nearest navigation point to it that the network
//       reaches, then asked again.
//       Walks our pawn (the possessed squadmate on a client) along the level's path network (Controller.FindPathToward /
//       FindPathTo, straight on when there is no path), steering the view and holding the forward axis (PlayerInput.aBaseY),
//       so triggers, streaming and doors react as for a player. BLOCKED: no 40 units of progress in 4 s. `goto stop` ends it.
//   shoot <target> [ms 1500]                 SHOOT DONE <target> after <s> s (dead|time) | SHOOT FAILED <why>
//       Aims the view at the target and holds PlayerController.StartFire(0) until it dies or ms run out (StopFire).
//   expect <row> [peer] <name> <field> <a> [<b> [<c>]]   EXPECT OK <row> ... | EXPECT FAIL <row> ...
//       Compares the state net's newest value (ours, or the peer's: the host's on a client, Player 2's on the host) for
//       <name>/<field> (StateNet field names: present, hidden, location, health, ...); location within 250 units, health 50.
//   wheel <power name part|slot 1-8>        WHEEL DONE <power> ... | WHEEL FAILED <why>      (v0.21.25)
//       The game's own power wheel: the current game mode's EnterCommandMenu (as the wheel key), then on the wheel
//       SFXSFHandler_PowerWheel.HoverPowerIcon + SelectCurrentPower on our pawn's icon, then ExitCommandMenu (key up), so the
//       cast goes through the same path as a person's (the host's PowerCastFx diagnostic sees it too).
//   cover here|nearest|exit [seconds 60]   COVER IN <how> after <s> s ... | COVER OUT after <s> s | COVER FAILED <how>: <why> (v0.21.38)
//       The action key's own path: SFXGameModeDefault.TryAcquireCover(wide) / TryExitCover on the current game mode, then waits
//       for BioPawn.IsInCover. `here` takes the cover within reach; `nearest` first walks (goto) to the nearest CoverLink slot
//       within 3000 units; `exit` leaves it (retried every 0.5 s: the game lets go only 0.65 s after taking cover).
//   goto follow <target> [distance 250] [seconds 600]   (v0.21.223)  FOLLOW NEAR | FOLLOW STUCK (goes on) | GOTO STOPPED | GOTO TIMEOUT
//       Walks after a moving actor and stands still within the distance, until `goto stop`; it holds during cinematics, and looks for
//       the target again (same words) when it is gone.
//   newgame [m|f]                       NEWGAME ASKED | NEWGAME FAILED <why>      (v0.21.223) the main menu's own New Game
//   charcreate iconic [class] [gametype 1] [bonus 0]   CHARCREATE DONE ... | CHARCREATE FAILED <why>   (v0.21.223)
//       Waits up to 90 s for the character screen, then its own "start with the default Shepard" (HandleEvent 3).
//       It writes a new career, and the profile's reply mode and gametype setting (gametype 0 action, 1 role playing, 2 story).
// Targets: ActorName_N, tag=<tag>, a full path, `nearest` (the nearest live host enemy), body<n>. Game thread only.

#include <cstdint>
#include <string>
#include <vector>

#include "EngineBridge.hpp"

namespace ME3Coop {

class RecipeSteps {
public:
    static RecipeSteps& Get();
    void Tick();                                            // game thread, every tick
    void WaitState(const std::string& args);
    struct GoLeg { UObject* target = nullptr; FVector point; std::string label; };
    void Goto(const std::vector<GoLeg>& legs, float radius, double seconds);
    void StopGoto(const char* why);
    using Finder = UObject* (*)(const std::string&, int*);
    void Follow(UObject* target, const std::string& label, float distance, double seconds, Finder find);   // v0.21.223
    void NewGame(const std::string& args);
    void CharCreate(const std::string& args);
    void Shoot(UObject* target, const std::string& label, double ms);
    void Expect(const std::string& args);
    static UObject* NearestHostEnemy();                     // the nearest live host enemy here (its puppet on a client)
    // v0.21.127 (003514): the nearest live host enemy with a clear line from the camera (its middle, +40 or +70); nullptr if none
    static UObject* ClearHostEnemy(int* tried = nullptr);
    // v0.21.127: the first of the target's middle, +40, +70 a trace from `from` reaches (the target hit, or nothing within 80 units
    // short of it); -1: all blocked. actors: actors block too (else world geometry only); blockedBy: what stopped the first try
    static int SightHeight(const FVector& from, UObject* target, bool actors, std::string* blockedBy = nullptr);
    void Wheel(const std::string& power);
    void Cover(const std::string& args);
private:
    void TickCover(double now);
    bool InCover();
    bool TryAcquire(std::string& why);
    RecipeSteps() = default;
    bool CheckConds(const std::string& conds, std::string& failed);
    void TickWait(double now);
    void TickGoto(double now);
    bool FollowTick(double now, APawn* me);   // v0.21.223: true = walk on toward the target
    void TickCharCreate(double now);
    void StartLeg(double now);
    UObject* NearestReachableNode(const FVector& goal, const FVector& from);
    void TickShoot(double now);
    void TickWheel(double now);
    void ReleaseInput();

    // waitstate
    bool m_waiting = false;
    std::string m_waitConds;
    double m_waitStartMs = 0, m_waitUntilMs = 0;
    // goto
    bool m_going = false;
    UObject* m_goTarget = nullptr;
    FVector m_goPoint;
    std::string m_goLabel;
    float m_goRadius = 150.0f;
    double m_goStartMs = 0, m_goUntilMs = 0, m_goNextPathMs = 0, m_goProgressMs = 0;
    FVector m_goWaypoint, m_goProgressAt;
    bool m_goHasPath = false;
    uint64_t m_goEpoch = 0;
    std::vector<GoLeg> m_goLegs;
    size_t m_goLeg = 0;
    std::string m_goAll;
    UObject* m_goVia = nullptr;
    std::vector<UObject*> m_goRoute;   // v0.21.28: the node phase's route (NearestReachableNode)
    int m_goNoPath = 0;
    bool m_goViaTried = false;
    // v0.21.223: goto follow
    bool m_goFollow = false, m_folNear = false, m_folHeld = false, m_folLost = false;
    Finder m_folFind = nullptr;
    double m_folFindMs = 0;
    int m_folLogs = 0;
    // v0.21.223: charcreate, waiting for the screen
    double m_ccUntilMs = 0, m_ccSeenMs = 0, m_ccLookMs = 0;
    UObject* m_ccHandler = nullptr;
    std::string m_ccClass;
    int m_ccGameType = 1, m_ccBonus = 0;
    // shoot
    bool m_shooting = false;
    UObject* m_shootTarget = nullptr;
    std::string m_shootLabel;
    double m_shootStartMs = 0, m_shootUntilMs = 0;
    double m_shootPressMs = 0;          // v0.21.122 (003490): the last StartFire (a semi-automatic gun fires once a press)
    int m_shootPresses = 0;
    float m_shootHealth0 = -1.0f, m_shootShields0 = -1.0f;   // the target here when the shoot began
    bool m_shootHitLogged = false;      // v0.21.123: the first tick the target's LastHitBy names our controller
    float m_shootAimZ = 0.0f;           // v0.21.125: units above the target's middle we aim at (the first height in sight)
    int m_shootRayLogs = 0;             // v0.21.126: view-ray checks logged this shoot (at the 2nd and 5th press)
    // wheel: 1 opening, 2 open (select), 3 selected (close)
    int m_wheelStep = 0;
    std::string m_wheelPower, m_wheelPicked;
    double m_wheelStartMs = 0, m_wheelStepMs = 0;
    // cover: 1 walking to the slot, 2 settling after the walk, 3 waiting to be in cover, 4 leaving
    double m_aimUntilMs = 0;   // v0.21.211: 'cover aim'
    bool m_aimZoomed = false;
    int m_aimAction = 0;
    void TickAim(double now);
    int m_coverStep = 0;
    std::string m_coverHow;
    FVector m_coverPoint;
    double m_coverStartMs = 0, m_coverStepMs = 0, m_coverUntilMs = 0, m_coverRetryMs = 0;
};

} // namespace ME3Coop
