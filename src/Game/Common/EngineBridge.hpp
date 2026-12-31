#pragma once
// EngineBridge: the single gateway to Unreal Engine 3 objects in MassEffect3.exe.
//
// THREADING RULE: every function in this header that touches engine memory must run on
// the game thread. The game thread is identified on the first PlayerTick event seen by
// the ProcessEvent hook; TickGameThread() runs exactly once per PlayerTick, so engine work
// always happens at the same, well-defined point of the frame (v0.3.x ran it inside
// whatever ProcessEvent call happened next, on any thread).
//
// Other threads (Present/ImGui, WndProc, network) may only:
//   * call QueueGameThreadTask()
//   * read the published GameSnapshot (GameState.hpp)

#include <Windows.h>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "SdkLayout.hpp"

namespace ME3Coop {

// ---------------------------------------------------------------------------
// Minimal engine types. Objects are opaque; fields are read through Field<T>()
// with offsets from SdkLayout.hpp.
// ---------------------------------------------------------------------------
struct UObject {};
using UClass = UObject;
using UFunction = UObject;
using AActor = UObject;
using APawn = UObject;
using AController = UObject;

template <class T>
inline T& Field(const void* base, size_t offset) {
    return *reinterpret_cast<T*>(reinterpret_cast<uint8_t*>(const_cast<void*>(base)) + offset);
}

template <class T>
struct TArray {
    T* Data;
    int32_t Count;
    int32_t Max;
};

struct FVector {
    float X = 0, Y = 0, Z = 0;
    FVector() = default;
    FVector(float x, float y, float z) : X(x), Y(y), Z(z) {}
    FVector operator+(const FVector& b) const { return { X + b.X, Y + b.Y, Z + b.Z }; }
    FVector operator-(const FVector& b) const { return { X - b.X, Y - b.Y, Z - b.Z }; }
    FVector operator*(float s) const { return { X * s, Y * s, Z * s }; }
    float SizeSquared() const { return X * X + Y * Y + Z * Z; }
    float Size() const { return std::sqrt(SizeSquared()); }
    float Size2D() const { return std::sqrt(X * X + Y * Y); }
};

struct FRotator {
    int32_t Pitch = 0, Yaw = 0, Roll = 0;
    FRotator() = default;
    FRotator(int32_t p, int32_t y, int32_t r) : Pitch(p), Yaw(y), Roll(r) {}
};

// Pointer sanity check for values read out of engine memory. Uses IsBadReadPtr, which is
// slow: keep it out of per-call hot paths (ProcessEvent hook).
inline bool IsValidReadPtr(const void* p, size_t size = 8) {
    if (!p) return false;
    uintptr_t addr = reinterpret_cast<uintptr_t>(p);
    if (addr < 0x10000 || addr >= 0x7FFFFFFFFFFF) return false;
    return !IsBadReadPtr(p, size);
}

class EngineBridge {
public:
    static EngineBridge& Get();

    // ---- Lifecycle (init thread) -------------------------------------------------
    bool TryInstallProcessEventHook();          // returns true once hooked
    bool IsHooked() const { return m_hooked.load(); }

    // ---- Threading ---------------------------------------------------------------
    bool IsOnGameThread() const;
    void QueueGameThreadTask(std::function<void()> task);
    // v0.18.6 (WORKLIST_2026-10-21 T1.1): game thread only; runs once this frame's PlayerTick has returned (outside our
    // tick and the game's own PlayerTick), for work the engine must not do inside a script call (travel).
    void QueueAfterTick(std::function<void()> task);
    double MsSinceLastTick() const;             // any thread; for the overlay
    double MsSinceGameThread() const;           // v0.16.8: since "game thread identified" (1e9 before it)
    static double NowMs();                      // monotonic clock, any thread
    // v0.21.257 (me2-qa 004241, F4241-1): what took longest in this tick, for the slow tick lines. Game thread only; times include what ran within
    struct TickTrace {
        int packets = 0, tasks = 0;
        double packetMs = 0, taskMs = 0, callMs = 0;   // the longest one of each
        int packetType = -1;
        std::string call;                              // the longest call into the game: "Function on Object"
        double partMs = 0;                             // v0.21.261 (me2-qa 004262: 0 packets, 0 tasks, 1 s): the longest part with Windows or Steam calls
        const char* part = "";
        void Part(const char* name, double ms) { if (ms > partMs) { partMs = ms; part = name; } }
    };
    TickTrace& Trace() { return m_trace; }

    // Called from the ProcessEvent hook (game thread). Do not call directly.
    void OnPlayerTick(UObject* playerController, float deltaSeconds);
    void OnAfterPlayerTick();                   // v0.18.6: after the original PlayerTick (QueueAfterTick)
    void OnProcessEventObserved(UObject* object, UFunction* function, void* parms);
    void OnCameraUpdated();
    bool IsDownOrDead(APawn* p);                // v0.4.7: bIsDead/bIsDowned, native Pawn.IsDead, or 0 health
    int CurrentGameMode();                      // SFXGameModeManager.CurrentMode (0 = normal play), -1 unknown
    int PublishedGameMode() const { return m_publishedGameMode.load(); }   // v0.11.1: same, any thread (last tick)
    // v0.4.5: conversation wheel input seen in ProcessEvent before it runs; false = swallow it.
    bool OnConversationInput(UObject* handler, bool interrupt, void* parms);
    // v0.6.0: a native squad command or power-wheel order for a henchman (hook). False = swallow it.
    bool OnHenchmanOrder(UFunction* function, void* parms);
    // v0.14.0: SFXGUI_Store.ExBuy(index) seen in ProcessEvent (a client's purchase goes through the host). False = swallow.
    bool OnStoreBuy(UObject* store, void* parms);
    // v0.18.2 (P8, ME3): SFXGUI_TeamSelect.FinalizeParty / ExSelectAppearance seen before they run. False = swallow.
    bool OnTeamSelectCall(UObject* gui, bool finalize, void* parms);
    void OnConversationOptionsUpdated(UObject* handler);   // after BioSFHandler_Conversation.UpdateConversationOptions
    // Probe convwatch: log conversation-related script events seen by the ProcessEvent hook.
    void SetPeWatch(bool on);
    void OnPeWatch(UObject* object, UFunction* function);
    // v0.13.0 (stage 9 §3/§4) probe functrace: every distinct Class.Function the ProcessEvent hook sees for a
    // while (filter: substring of either, case-insensitive), to find what the squad screen and stores call.
    void StartFuncTrace(double seconds, const std::string& filter);
    void OnFuncTrace(UObject* object, UFunction* function);
    void FuncTraceTick();

    // ---- Per-frame context (game thread) -----------------------------------------
#if ME_GAME == 1
    // v0.21.423 (E4733-1, ME2 RUNT 004733: a level trigger's event during a load read the controller the load had freed): m_pc is set by
    // the tick only, so between a load and the next tick it can name a freed one. Only the GObjects array is read, never the object
    UObject* PC() const { return IsLiveAt(m_pc, m_pcIndex) ? m_pc : nullptr; }
#else
    UObject* PC() const { return m_pc; }
#endif
    APawn* PlayerPawn() const;                  // pc->Pawn
    UObject* WorldInfo() const { return m_worldInfo; }
    uint64_t WorldEpoch() const { return m_worldEpoch; }   // increments on every new world
    double MsSinceWorldStart() const { return m_worldStartMs > 0 ? NowMs() - m_worldStartMs : 1e9; }   // v0.18.15: since this world (or map) began
    const std::string& MapName() const { return m_mapName; }
    bool InMission() const { return m_inMission; }
    bool InGame() const;                        // has a world and a player pawn
    // The local load has finished: >= 8 s in this world, a player pawn, unchanged for 3 s. Latches
    // until the next world. Clients mirror nothing before this (stage 2: forcing host streaming in
    // the first frame of a save load started the Normandy mission-launch flow on the client).
    bool WorldSettled() const { return m_settled; }
    float DeltaSeconds() const { return m_deltaSeconds; }

    // ---- Objects & names (game thread) -------------------------------------------
    TArray<UObject*>* GObjects() const;
    const char* Name(const UObject* obj) const;                    // plain name, no number
    std::string NameWithNumber(const UObject* obj) const;          // "SFXPawn_Geth_3"
    std::string FullPath(const UObject* obj, int maxDepth = 8) const; // "Pkg.Outer.Name_3"
    UClass* ClassOf(const UObject* obj) const { return obj ? Field<UClass*>(obj, Sdk::Object_Class) : nullptr; }
    bool IsA(const UObject* obj, const UClass* cls) const;
    bool IsA(const UObject* obj, const char* className);           // resolves + caches the class
    bool IsPendingKill(const UObject* obj) const;
    // v0.18.0 (client crash dumps 2026-10-18: Call on a door freed when its level streamed out): the object still
    // sits in its GObjects slot and so does its class. Reads only the object's index and class (no VirtualQuery).
    // Call and Name refuse objects that fail it. Always true for non-null objects if the start-up self-test failed.
    // v0.18.13 (WORKLIST_2026-10-24 J1: it crashed reading a class freed and unmapped by a level change): the object's
    // header is read only after IsBadReadPtr says it is mapped, so a stale pointer gives false instead of a crash.
    bool IsLiveObject(const UObject* obj) const;
    // v0.18.13 (J1): reads only GObjects: true while slot `index` still holds `obj` (for pointers kept with their index)
    bool IsLiveAt(const UObject* obj, int32_t index) const;
    // v0.21.336 (E4681-1): c's memory may be read. Cheap: normally one table look and one read of GObjects (the class's slot is
    // remembered), the full IsLiveObject only when that slot no longer holds it.
    bool IsLiveClass(const UClass* c) const;
    // v0.21.336: the parent of a live class; none when it has none or when it is already freed (`gone` says which)
    UClass* SuperClassOf(const UClass* c, bool* gone = nullptr) const;
    UClass* FindClass(const char* className);                      // cached
    UFunction* FindFunction(const char* functionName, const char* ownerClass); // cached
    bool FNameEquals(const Sdk::FNameRaw& a, const Sdk::FNameRaw& b) const { return a.Index == b.Index && a.Number == b.Number; }
    std::string FNameToString(const Sdk::FNameRaw& n) const;
    // v0.16.5: the FName for an existing ANSI name ("All"), by walking the name pools (cached). False if not found.
    bool FindName(const char* s, Sdk::FNameRaw& out);

    // Calls a UFunction through ProcessEvent. Refuses (and logs once) off the game thread.
    bool Call(UObject* target, UFunction* fn, void* parms);
    // v0.7.1: TermRagdoll, then the InRagdoll state's ForceEndRagdoll (GotoState Auto) if still a ragdoll.
    // Returns true if the pawn is out of PHYS_RigidBody; `how` says which step did it.
    bool EndRagdoll(APawn* pawn, std::string* how = nullptr);
    // v0.8.0 item 31: a combat voice line (ESFXVocalizationEventID) through SFXGRI.TriggerVocalizationEvent.
    bool TriggerVocalization(uint8_t id, APawn* instigator, APawn* recipient = nullptr);
    bool Call(UObject* target, const char* fnName, const char* ownerClass, void* parms);

    // Engine-allocated FString returned from a UFunction -> UTF-8 (does not free).
    static std::string FStringToUtf8(const Sdk::FStringRaw& s);

    // ---- Pawns (game thread) -----------------------------------------------------
    std::vector<APawn*> CollectPawns();        // walks WorldInfo.PawnList, skips pending-kill
    FVector Location(const AActor* a) const { return Field<FVector>(a, Sdk::Actor_Location); }
    FRotator Rotation(const AActor* a) const { return Field<FRotator>(a, Sdk::Actor_Rotation); }
    FVector Velocity(const AActor* a) const { return Field<FVector>(a, Sdk::Actor_Velocity); }
    AController* ControllerOf(const APawn* p) const { return p ? Field<AController*>(p, Sdk::Pawn_Controller) : nullptr; }
    Sdk::FNameRaw TagOf(const AActor* a) const { return Field<Sdk::FNameRaw>(a, Sdk::Actor_Tag); }

    // Moves a pawn we puppet (remote player / authoritative enemy) and feeds its
    // locomotion blend so it animates instead of sliding.
    // Returns false if the engine refused the move (SetLocation failed: encroaching geometry).
    bool ApplyPuppetTransform(APawn* pawn, const FVector& pos, const FRotator& rot, const FVector& vel);
    // Probe switches for puppet animation experiments (v0.4.4): bit 0 = force PHYS_Walking,
    // bit 1 = leave Acceleration to the engine, bit 2 = move with Actor.Move (no teleport).
    int PuppetMode() const { return m_puppetMode; }
    void SetPuppetMode(int m) { m_puppetMode = m; }

    // AI control via the game's own SFXAI_NativeBase.EnableAI(bEnable, requester) with a
    // co-op-only requester bit, so we never override a disable the game requested.
    bool SetAIEnabled(APawn* pawn, bool enabled);

    // Player-controller possession (client takes over its companion).
    bool PossessWithPlayerController(APawn* pawn);
    // v0.17.0: the first streaming level with a load/unload request still pending ("" = none); game thread.
    std::string StreamingPendingLevel();
    // v0.17.0 (LE3 detour only, P4.5): a FracturedStaticMeshActor took damage (post-call); any other "glass" actor did.
    void OnFractureDamaged(UObject* actor, void* parms);
    void OnGlassDamaged(UObject* actor, UFunction* function);
    // v0.18.0 (LE3 detour only, P2.2): SequenceOp.Activated is about to run on a Kismet op (pre-call).
    bool OnSeqOpActivated(UObject* op);
#if ME_GAME == 3
    // v0.18.4 (WORKLIST_2026-10-20d S3.5): a property's offset by name, for classes the SDK lacks (cooked into levels).
    // UProperty's Offset field isn't in the SDK; it is found once from Actor.Tag (0x1A0) and Pawn.Controller (0x374).
    int32_t PropertyOffset(UClass* cls, const char* name);
#endif          // false: skip the op (v0.18.4: a client's own streaming state change in a mission)
    // v0.18.0 (LE3 detour only, P4.4): SFXGUI_Elevator.ExGo(nRequest) (pre-call): log the deck asked for and the screen's.
    void OnElevatorGo(UObject* gui, void* parms);
    // v0.17.0: a streaming level's state here: -1 not a streaming level of this world, 0 not loaded, 1 loaded but not
    // visible (or still loading), 2 loaded and visible. Case-insensitive package name; game thread.
    int StreamingLevelState(const std::string& package);
    // v0.19.18 (ME2 WORKLIST_2026-10-27c item 2): that streaming level's own package FName (FindName is case-sensitive and
    // ME2 names BioH_SelectGUI `bioh_selectgui`); false when this world doesn't list it. Game thread.
    bool StreamingLevelName(const std::string& package, Sdk::FNameRaw& out);
    double MsSinceLastPossess() const { return m_lastPossessMs <= 0 ? 1e9 : NowMs() - m_lastPossessMs; }   // v0.17.0
    bool PossessWithController(AController* controller, APawn* pawn);   // e.g. hand a pawn back to its AI
    void SetViewTarget(AActor* target);
    // Locks/unlocks move+look input through the game's own counters (PlayerController.IgnoreMoveInput
    // / IgnoreLookInput), once per lock. v0.4.4 and earlier flipped bCinemaDisableInput* directly,
    // which unbalanced the counters when a local cutscene toggled cinematic mode at the same time
    // (stage 3 run 3: the client's look input stayed off after the cutscene).
    void SetInputLocked(bool locked);
    bool InputLockedByUs() const { return m_inputLocked && m_lockedPc == m_pc; }

    // Health / shields (BioPawn events). Values < 0 mean "unavailable".
    float GetHealth(APawn* p);
    float GetMaxHealth(APawn* p);
    float GetShields(APawn* p);
    float GetMaxShields(APawn* p);
    bool SetHealth(APawn* p, float value);
    bool SetMaxHealth(APawn* p, float value);   // v0.6.0: InitializeMaxHealth on the damage module (health = max)
    bool GetAIDamageScale(float& out);         // v0.6.0: SFXDifficultyHandler.OutAIDamageScale (additive: factor = 1 + it)
    bool SetAIDamageScale(float v);
    bool SetShields(APawn* p, float value);
    bool IsDead(const APawn* p) const;
    void SetMin1Health(APawn* p, bool enabled);
    bool ApplyDamage(APawn* victim, float amount, APawn* instigatorPawn, const char* damageType = "SFXDamageType");

    // Camera
    bool GetCameraPOV(FVector& loc, FRotator& rot, float& fov) const;
    void SetCameraPOV(const FVector& loc, const FRotator& rot, float fov);
    AActor* GetViewTarget();

    // Maps
    std::string QueryMapName();                 // native WorldInfo.GetMapName(true)
    static bool IsCombatMissionMap(const std::string& mapName);
    bool ExecuteConsoleCommand(const std::wstring& cmd);
    // Difficulty (v0.6.0): 0-4 = Narrative, Casual, Normal, Hardcore, Insanity; -1 if unavailable.
    // Medi-gel (v0.6.0): the pawn's inventory resource 1. -1 if unavailable.
    int GetMedigel(APawn* pawn);
    int GetPlotBool(int index);                 // 1 / 0, -1 if the plot table is unavailable
    bool AdjustMedigel(APawn* pawn, int delta);
    int GetDifficulty();
    bool SetDifficulty(int level);              // runtime only, not the profile
    static const char* DifficultyName(int level);
    void ReturnToMainMenu(const std::string& why, bool force = false);   // client after a session ends (setting-gated); force: to load a save there (v0.11.0)

    // Save game
    UObject* SfxEngine();                       // the live SFXEngine (cached)
    UObject* CurrentSaveGame();
    std::string CurrentSaveFilename();          // from SFXEngine.CurrentSaveGame->Filename, may be empty
    // v0.4.4 save/load automation (stage 3 run 2: joining took a manual save and a manual load).
    bool CanSave(std::string* reason = nullptr);    // BioPlayerController.CanSave (false in combat, cutscenes...)
    bool QuickSave();                               // BioPlayerController.QuickSave -> <career>\QuickSave.pcsav
    // Loads <career>/<file> the way the Load menu does: SFXEngine.QueueSaveGameCommand(Load) with
    // SFXEngine.LoadSaveFromCallback as the callback. Works from the main menu and in game.
    bool LoadSaveFile(const std::string& career, const std::string& file);
    bool AtTitleScreen();                           // v0.15.1: EntryMenu with a live SFXGUI_SplashScreen ("press any key"); GObjects scan

    // Weapons (v0.4.4)
    std::string WeaponClassName(const APawn* pawn) const;              // Pawn.Weapon's class, "" if none
    bool EquipWeaponByClass(APawn* pawn, const std::string& weaponClass); // from the pawn's own inventory

    // v0.14.0 (store purchases): SFXEngine.PlayerVariables by name (the TMap read, each hit confirmed with
    // GetPlayerVariable); false if the name has no variable yet. Case-insensitive.
    bool FindPlayerVariable(const std::string& name, Sdk::FNameRaw* key, int* value);
    UObject* FindDefaultObject(const UClass* cls);                      // its "Default__" object (GObjects scan)
    UObject* FindObjectByPath(const std::string& path, const char* className);   // FullPath match, case-insensitive

    // Diagnostics
    void DumpPawnsToLog();

    // Hook state (used by the ProcessEvent detour)
    struct HookState;
    std::unordered_map<std::string, int> m_peWatchCounts;   // probe convwatch
    std::unordered_map<std::string, uint32_t> m_traceCounts;  // probe functrace
    std::string m_traceFilter;
    double m_traceUntilMs = 0;
    uint64_t m_traceCalls = 0;

private:
    EngineBridge();
    void RunGameThreadTick();
    TickTrace m_trace;
    void RefreshContext();
    // v0.16.0: the game layer's part of RefreshContext (<game>/EngineBridgeGame.cpp): what its ProcessEvent
    // detour watches, and whether this world is a combat mission.
    void RefreshGameHooks();
    bool DetectInMission();

    std::atomic<bool> m_hooked{false};
    std::atomic<DWORD> m_gameThreadId{0};
    std::atomic<double> m_lastTickMs{0.0};
    std::atomic<double> m_gameThreadSinceMs{0.0};
    double m_lastPossessMs = 0;
    std::atomic<int> m_publishedGameMode{-1};    // v0.11.1: for WndProc (chat key only in normal play)

    std::mutex m_queueMutex;
    std::vector<std::function<void()>> m_queue;
    std::vector<std::function<void()>> m_afterTick;   // v0.18.6: game thread only
    bool m_menuTravelQueued = false;                  // v0.18.6 (ME3): ReturnToMainMenu runs after the tick

    UObject* m_pc = nullptr;
    int32_t m_pcIndex = -1;                           // v0.21.423: its GObjects slot
    UObject* m_worldInfo = nullptr;
    uint64_t m_worldEpoch = 0;
    int32_t m_worldInfoIndex = -1;    // v0.18.14 (K1): the WorldInfo's GObjects slot, its last GRI and clock (RefreshContext)
    UObject* m_worldGri = nullptr;
    float m_worldClock = 0.0f;
    std::string m_mapName = "None";
    bool m_inMission = false;
    float m_deltaSeconds = 0.016f;
    double m_lastMapQueryMs = 0.0;
    double m_worldStartMs = 0.0, m_settlePawnSinceMs = 0.0;
    APawn* m_settlePawn = nullptr;
    bool m_settled = false;
    bool m_inTick = false;
    int m_puppetMode = 0;
    bool m_inputLocked = false;
    UObject* m_lockedPc = nullptr;

    void RebuildObjectIndex();
    void RefreshObjectIndex(const char* missing);   // v0.21.189: after a miss: rebuilds only if the loaded classes or functions changed
    uint64_t ClassesFingerprint();
    bool ClassInChangedSlot();                      // v0.21.192
    std::vector<const UObject*> m_indexSeen;        // the GObjects pointers at the last look: compared only, never read through
    const UClass* m_classClass = nullptr;
    const UClass* m_functionClass = nullptr;
    double m_indexFullMs = -1e9;
    uint64_t m_indexPrint = 0;
    int m_indexBuilds = 0, m_indexSame = 0;         // since the last line
    double m_indexWorstMs = 0, m_indexLogMs = 0;
    struct IndexedClass { UClass* cls; int32_t index; };            // v0.18.13 (J1): tested by IsLiveAt, never read
    std::unordered_map<std::string, IndexedClass> m_classIndex;
    std::unordered_map<std::string, UFunction*> m_funcIndex;
    std::unordered_map<std::string, UFunction*> m_virtualCache;   // "<classptr>.<fn>" -> resolved override
    double m_lastIndexBuildMs = -1e9;
    int m_staleClassLogs = 0;                                     // v0.18.12 (G1): "the class ... was freed" lines
    std::unordered_map<std::string, bool> m_warnedOnce;
    bool m_liveCheckOn = false;                                   // v0.18.0: set by CheckObjectIndexLayout()
    bool m_liveCheckRetested = false;                             // v0.18.0: the game-thread retest ran
    void CheckObjectIndexLayout();
    void WarnDeadObject(const UObject* obj, const char* what);
};

} // namespace ME3Coop
