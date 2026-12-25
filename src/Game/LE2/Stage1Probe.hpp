#pragma once
#include <unordered_map>
#include <unordered_set>
// v0.16.1 (ME2 port, Stage 1): the probe commands that answer docs/RESEARCH_LE2.md in game, single PC, no network.
// Driven by Logs\ExtranetCoop_ME2.probe.txt (ME2LECoop.probe.txt before v0.21.0) (ProbeConsole -> GameLayer::RunProbeCommand). Every value it reads comes from
// LE2's SdkLayout.hpp (SDK-sourced, unverified): the point of Stage 1 is to see whether those reads make sense.

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "EngineBridge.hpp"

namespace ME3Coop {

class Stage1Probe {
public:
    static Stage1Probe& Get();
    struct LandBlocked { UObject* planet; int32_t gobj; void* data; int32_t count; };   // v0.19.154 (probe galaxy landblock)
    struct LandEvent { UObject* evt; int32_t gobj; std::vector<uint32_t> savedFlags; int32_t count; };   // v0.19.155
    void Run(const std::string& line);   // game thread
    void Tick();                         // game thread, every PlayerTick
    struct SaveStamp { std::wstring name; uint64_t size = 0; uint64_t written = 0; };   // v0.21.97: a save folder's file

private:
    Stage1Probe() = default;
    APawn* FindPawn(const std::string& tagOrPlayer);
    void Globals();
    void DumpSquad();
    void Streaming(const std::string& filter);
    // v0.21.28 (automation item 3, me2-qa 001878-001880): `streaming show|hide|load <level>`; the level being waited on
    UObject* m_streamWait = nullptr;
    std::string m_streamWaitName;
    bool m_streamWaitShow = false;
    double m_streamWaitUntilMs = 0;
    uint64_t m_streamWaitEpoch = 0;
    std::string HiddenHint() const;
    // v0.21.30 (me2-qa 001900: goto walked Legion into BioTriggerStream_4, which streamed 103HubRoom1 out again 1.5 s later):
    // `streaming show <level> keep` shows it again whenever it is hidden, until `streaming hide <level>`, `streaming keep off` or a new world
    struct KeptLevel { UObject* ls; std::string name; int reshown; };
    std::vector<KeptLevel> m_keptLevels;
    uint64_t m_keptEpoch = 0;
    double m_keptCheckMs = 0;
    std::string m_hiddenHint;   // FindActor: a match in a level that isn't visible (said by the caller's 'nothing called' line)
    void Health(const std::string& tag);
    void SetAI(const std::string& tag, bool enable);
    void ConvInfo();
    void SaveInfo();
    void OpenMap(const std::string& map);   // v0.21.97 (A4): 'open <map>', then the world it settles on
    void SaveNew(const std::string& arg);   // v0.21.97 (A4): a manual save into the career's next free Save_NNNN only
    void SaveNewCheck();
    void Teleport(float dist);
    void NativeInfo(const std::string& ownerDotFunction);
    // v0.16.2 (Stage 1 run 2)
    void Powers(const std::string& tag);
    void RankHelper(const std::string& args);
    void TalentPoints(const std::string& args);
    void GrantXP(const std::string& args);   // v0.21.15
    void Cast(const std::string& args);
    void Doors();
    void Plot(int id);
    void Enemies();
    void Keybinds(const std::string& filter);
    bool IsSquadOrPlayer(APawn* p);
    // v0.16.8 (Stage 1 run 4: WORKLIST_2026-10-17 §2/§3)
    AActor* FindActor(const std::string& what, std::string* how);
    AActor* NearestHostileOrSpawn(std::string* how);
    void Goto(const std::string& args);
    void Face(const std::string& args);           // v0.19.50: ME1's face probe (me2-qa 000627)
    void Shoot(const std::string& args);          // v0.21.28 (automation item 3): face + PlayerController.StartFire, StopFire later
    double m_shootStopMs = 0;
    UObject* m_shootWeapon = nullptr;             // v0.21.62: the weapon held at StartFire and its AmmoUsedCount then
    float m_shootUsed0 = 0;                       // v0.21.63: AmmoUsedCount is a float (SDK LE2 ASFXWeapon 0x90C)
    // v0.21.68 (me2-qa 002269: 'rounds used -12' when a reload fell inside the shoot): AmmoUsedCount sampled every tick; a drop is a
    // reload, and the rounds after it count from 0
    float m_shootUsedLast = 0, m_shootUsedSum = 0;
    int m_shootReloads = 0;
    void SampleShootAmmo(UObject* w);
    std::string ShootWeaponState(UObject* w);
    UObject* m_shootDirect = nullptr;             // v0.21.63: a weapon started directly (Weapon.StartFire), stopped with StopFire
    void Weapon(const std::string& arg);          // v0.21.62: weapon [class part]: list the inventory or take a weapon
    uint64_t m_shootEpoch = 0;
    bool FaceOnce(bool log);
    AActor* m_faceTarget = nullptr;
    double m_faceUntilMs = 0;
    uint64_t m_faceEpoch = 0;
    float m_faceUp = 30.0f;                       // v0.19.51: aim this far above the target's location
    AActor* m_gotoTarget = nullptr;               // v0.19.52: the last goto's target, pawn and spot (for `face nearest`)
    APawn* m_gotoPawn = nullptr;
    FVector m_gotoSpot{};
    double m_gotoAtMs = 0;
    uint64_t m_gotoEpochF = 0;
    void Fight(const std::string& args = std::string());
    void Reply(const std::string& args);
    void SetPool(const std::string& args, bool shields);
    void Min1(const std::string& args);
    void Invulnerable(const std::string& args);   // v0.19.47: squad health and shields held full
    void InvulnerableTick(double now);
    void Fragile(const std::string& args);   // v0.21.224: one living pawn held at 1 health, no shields
    void FragileTick();
    void PawnState(const std::string& tag);
    void Revive(const std::string& tag);
    void Possess(const std::string& tag);
    void HandBack();
    void HenchRecords();
    void Door(const std::string& args);
    void SkillGame(const std::string& args);   // v0.21.186
    void KismetScan();
    void KismetPoll();
    void OpsOffTick(double now);   // v0.21.104 (n18b): 'opsoff <filter>': matching Kismet ops' inputs held off (test only)
    std::vector<std::string> m_opsOff;
    std::vector<std::pair<UObject*, int32_t>> m_opsOffDone;
    uint64_t m_opsOffEpoch = 0;
    double m_opsOffScanAtMs = 0;
    struct UsedEvent { UObject* evt; int32_t slot; int32_t count; };
    std::vector<UsedEvent> m_usedEvents;
    bool m_kismetWatch = false;
    uint64_t m_kismetEpoch = 0;
    double m_kismetScanAtMs = 0;
    double m_replyCheckAtMs = 0;
    // v0.19.11 (Track 3 item 6 research): react watch <s> | play <n> [tag|nearest]
    void React(const std::string& args);
    void ReactWatchTick(double now);
    double m_reactUntilMs = 0, m_reactNextMs = 0;
    std::vector<std::pair<APawn*, int>> m_reactLast;
    int m_reactLogs = 0;
    // v0.19.96 (REVIEW O2, ME1's v0.20.43/47 probe for ME2): animwatch <tag|name|off> [s]: speed, physics, weighted sequences, lists
    void AnimWatch(const std::string& args);
    // v0.19.114 (the Hammerhead gunner, research): hammer [s|off]: every vehicle each second (driver, controller and its
    // rotation, weapon, place, physics, hidden) and our PC's pawn and view target
    void HammerWatch(const std::string& args);
    void HammerWatchTick(double now);
    double m_hammerUntilMs = 0, m_hammerNextMs = 0;
    // v0.19.147 (the user 11 Nov ~16:25, idea 2: a vehicle for each player in the Firewalker sections; research): `hammer spawn`
    // makes another Hammerhead from the level's own vehicle's archetype (never a live actor as the template), `hammer drive`
    // / `leave` enter and leave one the game's way (Vehicle.TryToDrive / DriverLeave, as Controller.OnPossess does), `hammer remove`
    void HammerSpawn(const std::string& args);
    // v0.19.149 (the user 11 Nov ~18:45: the galaxy map for every player, probes first): `galaxy watch [s]` logs the party's map
    // resources (credits, the four minerals, probes, fuel) and the current planet's mineral features on change, twice a second;
    // `galaxy give <resource 0-9> <amount>` adds through SFXInventoryManager.AdjustResource (does the open map's display follow?)
    void Galaxy(const std::string& args);
    void GalaxyTick(double now);
    double m_galaxyUntilMs = 0, m_galaxyNextMs = 0;
    // v0.21.130 (me2-qa, the 15 Dec #2 repro): `galaxy stick <x> <y> [s]` holds the galaxy handler's left stick for s seconds
    void GalaxyStickTick(double now);
    double m_stickUntilMs = 0, m_stickNextMs = 0;
    float m_stickX = 0, m_stickY = 0;
    std::string m_galaxyLast;
    // v0.19.154 (research: can a client pilot's native landing be stopped?): `galaxy landblock on` empties every BioPlanet.MapName here
    // (its Count only; the buffer stays the engine's), `off` puts the counts back where the buffer is unchanged
    std::vector<LandBlocked> m_landBlocked;
    // v0.19.155 (QA 001187: with MapName empty the map didn't load, but the client's PlanetLanding Kismet ran, a plot transition among
    // it, and the screen stayed black): the PlanetLanding events' output links off too, their trigger counts watched
    std::vector<LandEvent> m_landEvents;
    void LandWatchTick();
    std::vector<UObject*> m_hammerSpawned;
    // v0.21.119 (the user, 15 Dec ~08:00, DECISIONS: "see if you can work out the issue with adding bodies"; the Arrival fallback):
    // shepbody spawn [world|pawn] [arch|none] [force] | follow [s] | info | remove: a second Shepard body, never possessed
    void ShepBody(const std::string& args);
    void ShepBodyTick(double now);
    std::vector<UObject*> m_shepBodies;
    double m_shepUntilMs = 0, m_shepNextLogMs = 0;
    int32_t m_shepYawOff = 0;   // v0.21.121: 'shepbody turn <deg>': added to the yaw the bodies follow (180 = they face us)
    bool m_shepPuppet = true;   // v0.21.120: follow through EngineBridge::ApplyPuppetTransform ('follow <s> set': SetLocation only, as .119)
    // v0.19.138 (heavy weapons, research): heavy [list] | give [class] | equip | back | refill on the pawn our PC plays
    void Heavy(const std::string& args);
    UClass* m_heavyPrev = nullptr;
    void HeavyWatchTick(double now);   // v0.19.141: heavy watch [s]
    double m_heavyWatchUntilMs = 0, m_heavyWatchNextMs = 0;
    std::unordered_set<const void*> m_heavySeen;
    std::unordered_map<const void*, std::string> m_heavyStates;
    // v0.19.116 (O6, power pets, research): pets [s|off]: every drone (SFXPawn_EngineerCombatDrone and kin) each second
    void PetWatch(const std::string& args);
    void Native(const std::string& args);      // v0.19.122 (research O1/O2): the exe image as loaded, vtable slots as RVAs
    void PetWatchTick(double now);
    double m_petUntilMs = 0, m_petNextMs = 0;
    std::string m_petLast;
    void AnimWatchTick(double now);
    void AnimWatchLine(APawn* p, FVector& last, double dt);   // v0.21.219: one pawn's line
    APawn* m_animPawn = nullptr;
    std::vector<std::pair<APawn*, FVector>> m_animMore;   // v0.21.219: the other pawns watched, with where each was last
    uint64_t m_animEpoch = 0;
    double m_animUntilMs = 0, m_animNextMs = 0, m_animLastMs = 0;
    FVector m_animLast;
    // v0.19.101 (P100-1: the host's copy reads Idle with its velocity intact): fielddiff <tag|name|off> [s]: the pawn's and its
    // BioPawnBehavior's 4-byte words that change from the snapshot taken at the start (at rest), first change each
    void FieldDiff(const std::string& args);
    // v0.19.106 (the user's decision: outfits at once): outfitlive <tag|name> <outfit value>|status
    void OutfitLive(const std::string& args);
public:
    std::string StartOutfitLive(APawn* p, int value);   // v0.19.110: "" = loading (or already worn), else why not
private:
    void OutfitLiveTick(double now);
    bool m_outfitWaiting = false;
    double m_outfitSinceMs = 0;
    uint64_t m_outfitEpoch = 0;
    UObject* m_outfitLevel = nullptr;
    APawn* m_outfitTarget = nullptr;
    std::string m_outfitLevelName, m_outfitTag;
    // v0.19.112 (000900: the change back to the level a pawn came from was a no-op, its own look already overwritten): each
    // pawn's own parts (mesh + materials) saved before its first swap, put back when it goes back to its own level
    struct SavedPart { UObject* comp = nullptr; UObject* mesh = nullptr; std::vector<UObject*> mats; };
    std::unordered_map<APawn*, std::vector<SavedPart>> m_outfitOwn;
    uint64_t m_outfitOwnEpoch = 0;
    void FieldDiffTick(double now);
    APawn* m_diffPawn = nullptr;
    UObject* m_diffBeh = nullptr;
    uint64_t m_diffEpoch = 0;
    double m_diffUntilMs = 0, m_diffNextMs = 0;
    std::vector<uint32_t> m_diffPawnBase, m_diffBehBase;
    std::vector<uint8_t> m_diffPawnSeen, m_diffBehSeen;
    int m_diffLogs = 0;
    UObject* m_doorCheck = nullptr;
    uint64_t m_doorCheckEpoch = 0;
    double m_doorCheckAtMs = 0;
    APawn* m_possessed = nullptr;
    AController* m_possessedAI = nullptr;

    bool m_noPause = false;                 // nopause: clear the pause flags every tick (the ME3 "no pause in co-op" rule)
    uint64_t m_noPauseCleared = 0;
    double m_clockUntilMs = 0;              // clock: game time vs real time over a while
    float m_clockGame0 = 0, m_clockReal0 = 0;
    double m_castCheckAtMs = 0;             // cast: the power's cooldown 1.5 s later
    double m_castReapplyAtMs = 0;           // v0.19.44: ApplyTacticalOrders again (the first only leaves the explore state)
    int m_castReapplies = 0;
    bool m_invulnerable = false;                // v0.19.47
    APawn* m_fragile = nullptr;                 // v0.21.224
    uint64_t m_fragileEpoch = 0;
    int m_fragileHeld = 0;
    double m_invulnerableLogMs = 0;
    int m_invulnerableRefills = 0;
    APawn* m_castPawn = nullptr;
    std::string m_castPower;

    // threads: count ticks for a while
    double m_threadsUntilMs = 0, m_threadsStartMs = 0;
    uint64_t m_threadsTicks = 0;
    // pausewatch: log changes of the pause flags with the game mode
    bool m_pauseWatch = false;
    int m_lastPause = -1;
    // convwatch: log changes of the current conversation's state
    bool m_convWatch = false;
    UObject* m_lastConv = nullptr;
    int32_t m_lastEntry = -99, m_lastSelected = -99, m_lastReply = -99;
    uint32_t m_lastInterruptFlags = 0;
    // loadsave: did a new world start?
    double m_loadCheckAtMs = 0;
    uint64_t m_loadCheckEpoch = 0;
    std::string m_loadCheckFile;
    // v0.21.97: open <map> (until a new world has a player pawn, or 60 s) and savenew (the folder before, checked 10 s later)
    double m_openUntilMs = 0;
    double m_openCompareAtMs = 0;           // v0.21.98: the career's files 30 s after the world settled
    std::wstring m_openDir;                 // v0.21.98: the current career's folder when 'open' was sent (empty: none)
    std::string m_openCareer;
    uint64_t m_openEpoch = 0;
    std::string m_openMap, m_openFrom;
    double m_saveCheckAtMs = 0;
    std::wstring m_saveDir, m_saveFile;
    std::string m_saveCareer;
    std::vector<SaveStamp> m_saveBefore;
    std::vector<SaveStamp> m_openBefore;
};

} // namespace ME3Coop
