#pragma once
// BodyProbe: stage-2 experiment for the Normandy walkaround system (v0.5 plan).
//
// Replacing client spectating with a body each client controls needs answers only the game can
// give: which pawn archetypes are loaded on the Normandy, whether a henchman archetype can be
// loaded there, whether Actor.Spawn with that template gives a walking pawn, and whether our
// PlayerController can possess and drive it. Every step is a button in Diagnostics and logs its
// result. Single player only (refused while a session is active). Game thread only.

#include <string>
#include <vector>

#include "EngineBridge.hpp"
#include "Interpolation.hpp"

namespace ME3Coop {

// v0.18.76 (user decision O7.1, proved by QA 000810): show an outfit at once. The squadmate to restyle for that tag (the one we
// play, the pawn with the tag, else that player's walk body; slot = the claiming player, -1 if unknown), and the restyle itself:
// the outfit's own BioH level loaded hidden, its copy's meshes and materials put on the target (the level stays loaded).
UObject* OutfitTargetFor(const std::string& tag, int slot);
bool OutfitLiveStart(const std::string& tag, int value, UObject* target, std::string& why);

class BodyProbe {
public:
    static BodyProbe& Get();
    bool TestGodOn() const { return m_testGod; }   // probe testgod: SquadRevive refills Shepard instead of a co-op down

    void ScanArchetypes();                          // log loaded pawn archetypes, pick one
    void LoadArchetype(const std::string& path);    // Object.DynamicLoadObject(path, class'Pawn')
    void SpawnFromArchetype();                      // Actor.Spawn(class, template) in front of Shepard
    void SpawnShepardCopy();                        // SFXGame.SpawnNewPlayerPawn(bCombatPawn=0)
    void PossessBody();                             // PlayerController.Possess(body)
    void BackToShepard();
    void DestroyBody();
    void ToggleFollow();                            // body mirrors us 2 m behind, 100 ms late (puppet path)
    // Experiment #1 (run 8): squadmates come in as streaming levels (BioH_*) in missions.
    void ListStreamingLevels(const std::string& filter); // all WorldInfo.StreamingLevels, uncapped
    void StreamLevelIn(const std::string& name);    // PlayerController.LevelStreamingStatusChanged(lvl,1,1,0)
    void AdoptHenchmanPawn();                       // use a placed SFXPawn_Henchman as the body
    void ListLevelActors(const std::string& package); // every live Actor whose path starts with package
    // Run 9: on the Normandy squadmates are SFXStuntActors (BioH_*_NC levels), not pawns.
    void AdoptActorByTag(const std::string& tag);   // use a placed actor (any class) as the body
    void SpawnCopyOfTagged(const std::string& tag); // Actor.Spawn(its class, template = its archetype)
    void BringBody();                               // SetLocation the body 1.5 m in front of Shepard
    // Run 12: animation and placement of the stunt-actor body.
    void DumpAnims(const std::string& filter);      // mesh, anim tree, slots (AnimNodeSlot), AnimSet sequences
    void PlayAnim(const std::string& args);         // "<slot#> <anim> [rate] [loop 0/1]"
    void StopAnim();
    void SetWalkAnims(const std::string& args);     // "<walkAnim> <runAnim> [slot#]": Follow plays them by speed
    void SetFollowOffset(const std::string& args);  // "<right> <back>" in units (default 120 60)
    void UnstreamLevel(const std::string& name);    // LevelStreamingStatusChanged(lvl, 0, 0, 0)
    void HideLevel(const std::string& name);        // v0.18.106 (QA 001037, V105-1): LevelStreamingStatusChanged(lvl, 1, 0, 0)
    void DumpAnimTree();                            // walk the body's instanced tree via Children
    void FindAnims(const std::string& args);        // "<seqSubstr> [setSubstr]": every loaded AnimSet
    void UseAnimSet(const std::string& setSubstr);  // add a loaded AnimSet to the body, UpdateAnimations
    void SeqPlay(const std::string& args);          // "<seq#> <anim> [rate] [loop] [child#]": AnimNodeSequence + blend
    // Run 14: the whole chain in one command, the prototype of the phase-2 body manager:
    // stream BioH_<Name>_00_NC -> spawn a copy of hench_<name> -> add HMM locomotion -> walk/run -> follow.
    void MakeBody(const std::string& name);
    void Tick();                                    // game thread, every frame

    std::string Status();                           // for the snapshot (game thread)

    // Automation: one line of Logs\ME3LECoop.probe.txt (v0.16.0: ProbeConsole in Game/Common reads the file and
    // calls this through GameLayer::RunProbeCommand). Lets the computer-use probe loop drive the probe without
    // clicking the overlay (injected mouse clicks don't reach ImGui reliably). Single player only, like the buttons.
    void RunCommand(const std::string& line);

private:
    BodyProbe() = default;
    bool Ready(const char* action, bool clientInSession = false);   // v0.21.164: true = a client in a session may too                 // in game, no session, same world
    void Adopt(UObject* spawned, const char* how);
    void DescribeBody();
    FVector InFrontOfPlayer(float distance) const;

    uint64_t m_epoch = 0;
    UObject* m_archetype = nullptr;
    APawn* m_body = nullptr;
    APawn* m_shepard = nullptr;                     // set while we possess the body
    bool m_bodyIsFullPlayerPawn = false;            // from SpawnNewPlayerPawn (raw Spawn + Possess crashed)
    bool m_bodyAdopted = false;                     // a level-placed actor: never Destroy it, just release
    bool m_bodyIsPawn = false;                      // pawn-only fields/calls are skipped otherwise
    bool m_aiDisabledByUs = false;
    UObject* m_streamLevel = nullptr;               // last LevelStreaming we asked to load
    std::string m_streamLevelName;
    double m_streamCheckAtMs = 0;
    int m_streamChecks = 0;
    void CheckStreamedLevel();
    std::string DescribeStreaming(UObject* lvl);
    AActor* FindActorByTag(const std::string& tag, bool placedOnly);
    UObject* BodyMeshComponent();                   // stunt BodyMesh or pawn Mesh, else null
    bool FindSequence(const std::string& name, Sdk::FNameRaw& out);
    void CollectSlots();
    void WalkTree(UObject* node, int depth, std::vector<UObject*>& seen, bool log);
    void UpdateFollowAnim(float speed);
    std::vector<UObject*> m_slots;                  // AnimNodeSlot instances of the body's tree
    std::vector<UObject*> m_seqNodes;               // AnimNodeSequence instances (stunt tree: #0 'MatineeAnim')
    UObject* m_stuntBlend = nullptr;                // BioAnimNodeBlendStuntActor (child 0 = MatineeAnim)
    bool m_walkUsesSeq = false;                     // follow anim drives m_seqNodes[m_walkSlot] instead of a slot
    double m_blendCheckAtMs = 0;
    int m_mbStage = 0;                              // MakeBody: 0 idle, 1 waiting for the level
    std::string m_mbName, m_mbTag;
    double m_mbStartMs = 0, m_mbDeadlineMs = 0;
    void TickMakeBody();
    bool PlayOnSeqNode(UObject* node, const Sdk::FNameRaw& anim, float rate, bool loop, int child);
    UObject* m_slotsFor = nullptr;                  // component m_slots belongs to
    int m_walkSlot = 0;
    Sdk::FNameRaw m_walkAnim{ 0, 0 }, m_runAnim{ 0, 0 }, m_idleAnim{ 0, 0 };
    bool m_hasIdle = false;                         // loop m_idleAnim when still (run 15: the gesture branch can be unbound)
    bool m_streamWantLoaded = true;
    bool m_walkAnimsSet = false;
    int m_animState = 0;                            // 0 idle, 1 walk, 2 run
    float m_offsetRight = 120.0f, m_offsetBack = 60.0f;
    bool m_follow = false;
    // v0.4.4 "orbit": drive the body around a fixed point with ApplyPuppetTransform, Shepard
    // standing still, to see whether a puppet pawn animates (stage 3 run 2: no animation on the host).
    bool m_orbit = false;
    APawn* FindPawnByTag(const std::string& tag);
    void ProbeArmHench(const std::string& args);     // v0.10.3 (D4): "<tag> [level]" InitializeHenchman on a streamed-in henchman
    void ProbeArchetypes(const std::string& filter);  // v0.10.3 (D5): loaded pawn archetypes matching a filter
    double m_loadCheckAtMs = 0;                  // v0.15.1: when to check that a loadsave started a new world
    uint64_t m_loadCheckEpoch = 0;
    std::string m_loadCheckFile;
    // v0.16.8: loadsave waits until the game thread has run this long (the 01:11 failure was 0.05 s after it started)
    static constexpr double kLoadWarmupMs = 5000.0;
    double m_loadAtMs = 0;
    // v0.21.69 (me3-qa 002669: the user's client reached Tuchanka before the host; on Runt the host always loads first): the
    // probe "slowload <s>" stops this copy's game thread for <s> seconds (1-20) at its next new world, as a slower PC would be
    int m_slowLoadMs = 0;
    uint64_t m_slowLoadEpoch = 0;
    void* m_slowLoadWorld = nullptr;
    // v0.21.69 (me3-qa 002670: Liara "falling" at a fixed height): "physwatch <s>" logs our pawn's physics, velocity, acceleration,
    // floor, base and collision every 0.5 s for <s> seconds (1-120)
    double m_physUntilMs = 0, m_physNextMs = 0;
    void PhysWatchTick();
    // v0.21.76 (me3-qa 002805-002824: Citadel II's Lot 9 fight kills a level-1 Shepard and keeps saving off, so no client
    // can join for E.3): test-only keeps, applied every tick on the host or alone, never on a client.
    // "testgod on|off": our pawn can't drop below 1 health and is refilled; "hostiles kill|freeze|off": every combat pawn
    // (EnemyCensus::IsCombatPawn), now and as it spawns, is killed (TakeDamage from us) or has its AI off;
    // "savegate open|off": the Kismet save block (BioSeqAct_ToggleSave's bKismetNoSave) is cleared while open
    bool m_testGod = false;
    bool m_testGodSquad = false;                 // v0.21.232 "testgod squad on|off": the co-op players' squadmates, on the host
    int m_hostiles = 0;                          // 0 off, 1 kill, 2 freeze
    bool m_saveGateOpen = false, m_saveGateCleared = false;
    int32_t m_saveGateReason = 0;
    double m_testKeepNextMs = 0;
    uint64_t m_hostilesEpoch = 0;
    std::vector<APawn*> m_hostilesDone;          // frozen (or logged as killed) in this world
    int m_hostilesKilled = 0, m_hostilesFrozen = 0;
    void TestKeepTick();
    std::string m_loadCareer, m_loadFile;
    void StartLoad();
    APawn* m_unityWatch = nullptr;               // v0.5.0 probe: log Unity power changes on this pawn
    uint64_t m_unityWatchEpoch = 0;
    // v0.21.87: downcopy's hold: the copy, its AI (m_bCanResurrect off meanwhile), when the hold ends, the world
    APawn* m_downHold = nullptr;
    UObject* m_downHoldAI = nullptr;
    double m_downHoldUntilMs = 0;
    uint64_t m_downHoldEpoch = 0;
    void TickDownHold();
    FVector m_orbitCenter;
    float m_orbitRadius = 300.0f, m_orbitSpeed = 250.0f;
    double m_orbitAngle = 0, m_orbitLastMs = 0, m_orbitLogMs = 0;
    void TickOrbit(double now);
    InterpolationBuffer m_followBuf;
    uint32_t m_followSeq = 0;
    int m_moveFailures = 0, m_moves = 0;
    float m_maxDrift = 0.0f;
    double m_lastFollowLogMs = 0;
    double m_describeAtMs = 0;
    std::string m_status = "Idle. Load a save on the Normandy (no session), then Scan.";
};

} // namespace ME3Coop
