#include "EngineBridge.hpp"
#include "Game/Common/ClassScan.hpp"

#include <MinHook.h>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "Core/CrashDump.hpp"
#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Network/SteamService.hpp"
#include "EngineHook.hpp"
#include "GameLayer.hpp"
#include "GameState.hpp"
#include "Gamepad.hpp"

namespace ME3Coop {

using namespace Sdk;

// ===========================================================================
// ProcessEvent hook. v0.16.0: the detour is the game layer's (EngineHook::GameDetour in
// <game>/EngineBridgeGame.cpp); the trampoline, the PlayerTick gate and the probe switches are shared.
// ===========================================================================
namespace EngineHook {
tProcessEvent g_origProcessEvent = nullptr;
std::atomic<uint32_t> g_playerTickName{ 0xFFFFFFFFu };
std::atomic<bool> g_peWatch{ false };
std::atomic<bool> g_funcTrace{ false };
}
using EngineHook::FastNameOf;
static void* s_processEventTarget = nullptr;

EngineBridge& EngineBridge::Get() {
    static EngineBridge instance;
    return instance;
}

EngineBridge::EngineBridge() = default;

double EngineBridge::NowMs() {
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

TArray<UObject*>* EngineBridge::GObjects() const {
    static const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    return reinterpret_cast<TArray<UObject*>*>(base + RVA_GObjects);
}

bool EngineBridge::TryInstallProcessEventHook() {
    if (m_hooked.load()) return true;
    TArray<UObject*>* objs = GObjects();
    if (!IsValidReadPtr(objs, sizeof(TArray<UObject*>)) || objs->Count <= 0 || !IsValidReadPtr(objs->Data)) return false;

    void* target = nullptr;
    const int limit = std::min(objs->Count, 2000);
    for (int i = 0; i < limit; ++i) {
        UObject* o = objs->Data[i];
        if (!IsValidReadPtr(o, 0x60)) continue;
        void** vt = Field<void**>(o, 0);
        if (!IsValidReadPtr(vt, (VTable_ProcessEvent + 1) * sizeof(void*))) continue;
        if (IsValidReadPtr(vt[VTable_ProcessEvent], 16)) { target = vt[VTable_ProcessEvent]; break; }
    }
    if (!target) return false;

    MH_STATUS st = MH_CreateHook(target, reinterpret_cast<void*>(&EngineHook::GameDetour),
                                 reinterpret_cast<void**>(&EngineHook::g_origProcessEvent));
    if (st != MH_OK && st != MH_ERROR_ALREADY_CREATED) {
        Log("EngineBridge: MH_CreateHook(ProcessEvent) failed: " + std::to_string(st));
        return false;
    }
    if (MH_EnableHook(target) != MH_OK) {
        Log("EngineBridge: MH_EnableHook(ProcessEvent) failed");
        return false;
    }
    s_processEventTarget = target;
    CheckObjectIndexLayout();   // v0.18.0
    m_hooked.store(true);
    char buf[64];
    snprintf(buf, sizeof(buf), "%p", target);
    Log(std::string("EngineBridge: UObject::ProcessEvent hooked at ") + buf +
        " - game-thread work runs on PlayerTick");
    return true;
}

// v0.18.0: IsLiveObject relies on GObjects[obj->Index] == obj. Checked at hook install (few objects exist yet: run
// 000051 saw 46) and again on the game thread once GObjects is full, sampling 2000 objects across the whole array; a
// wrong offset matches almost none, so 99% turns the check on. Otherwise it stays off rather than refusing every call.
void EngineBridge::CheckObjectIndexLayout() {
    TArray<UObject*>* objs = GObjects();
    if (!IsValidReadPtr(objs, sizeof(TArray<UObject*>)) || objs->Count <= 0 || !IsValidReadPtr(objs->Data)) return;
    int checked = 0, matched = 0;
    const int step = std::max(1, objs->Count / 2000);
    for (int i = 0; i < objs->Count && checked < 2000; i += step) {
        UObject* o = objs->Data[i];
        if (!IsValidReadPtr(o, 0x60)) continue;
        ++checked;
        if (Field<int32_t>(o, Object_Index) == i) ++matched;
    }
    m_liveCheckOn = checked >= 40 && matched * 100 >= checked * 99;
    Log("EngineBridge: object index self-test " + std::to_string(matched) + "/" + std::to_string(checked) +
        (m_liveCheckOn ? ": live-object check on" : ": live-object check OFF (index offset does not match)"));
}

bool EngineBridge::IsLiveObject(const UObject* obj) const {
    if (!obj) return false;
    if (!m_liveCheckOn) return true;
    const uintptr_t a = reinterpret_cast<uintptr_t>(obj);
    if ((a & 7) != 0 || a < 0x10000 || a >= 0x7FFFFFFFFFFF) return false;
    // v0.18.13 (WORKLIST_2026-10-24 J1, 000252/000265: an access violation at IsLiveObject+0x52 on a class the level change
    // had freed and unmapped): a freed object's memory may be gone, so look before reading its header. IsBadReadPtr
    // probes under the system's own exception handler (no VirtualQuery); objects are heap memory, never guard pages.
    constexpr size_t kHeader = (Object_Class > Object_Index ? Object_Class : Object_Index) + 8;
    if (IsBadReadPtr(obj, kHeader)) return false;
    const TArray<UObject*>* objs = GObjects();
    const int32_t idx = Field<int32_t>(obj, Object_Index);
    if (idx < 0 || idx >= objs->Count || objs->Data[idx] != obj) return false;
    // the object is in GObjects, so its class pointer is current; the class itself only through GObjects
    const UObject* cls = Field<const UObject*>(obj, Object_Class);
    const uintptr_t ca = reinterpret_cast<uintptr_t>(cls);
    if (!cls || (ca & 7) != 0 || ca < 0x10000 || ca >= 0x7FFFFFFFFFFF || IsBadReadPtr(cls, kHeader)) return false;
    const int32_t cidx = Field<int32_t>(cls, Object_Index);
    return cidx >= 0 && cidx < objs->Count && objs->Data[cidx] == cls;
}

bool EngineBridge::IsLiveAt(const UObject* obj, int32_t index) const {
    if (!obj || index < 0) return false;
    const TArray<UObject*>* objs = GObjects();
    return objs && objs->Data && index < objs->Count && objs->Data[index] == obj;
}

// v0.21.336 (E4681-1, me2-qa 004681: a client crashed in IsA, from the black screen search, just as the squad screen's level went out):
// a class can still be in GObjects while its parent is already freed, so every step up the parents is checked.
bool EngineBridge::IsLiveClass(const UClass* c) const {
    if (!c) return false;
    if (!m_liveCheckOn) return true;
    struct Slot { const UClass* cls; int32_t index; };
    static Slot s_slots[1024] = {};   // only a hint: IsLiveAt decides, so an old entry costs time, never a wrong answer
    const uintptr_t a = reinterpret_cast<uintptr_t>(c);
    Slot& s = s_slots[((a >> 4) ^ (a >> 14)) & 1023];
    const Slot kept = s;
    if (kept.cls == c && IsLiveAt(c, kept.index)) return true;
    if (!IsLiveObject(c)) return false;
    s.index = Field<int32_t>(c, Object_Index);
    s.cls = c;
    return true;
}

UClass* EngineBridge::SuperClassOf(const UClass* c, bool* gone) const {
    if (gone) *gone = false;
    UClass* up = c ? Field<UClass*>(c, Field_SuperField) : nullptr;
    if (!up || IsLiveClass(up)) return up;
    if (gone) *gone = true;
    static int s_lines = 0;
    if (s_lines < 10) {
        ++s_lines;
        char buf[48];
        snprintf(buf, sizeof(buf), "%p", static_cast<const void*>(up));
        Log(std::string("EngineBridge: the parent class of ") + Name(c) + " is gone (" + buf + "): not read (E4681-1)");
    }
    return nullptr;
}

// One line per caller (function name) and session of the game, so a log shows who held a stale pointer.
void EngineBridge::WarnDeadObject(const UObject* obj, const char* what) {
    std::string key = std::string("dead:") + what;
    if (m_warnedOnce[key]) return;
    m_warnedOnce[key] = true;
    char buf[48];
    snprintf(buf, sizeof(buf), "%p", static_cast<const void*>(obj));
    Log(std::string("EngineBridge: refused ") + what + " on an object that is gone (" + buf +
        "; freed, e.g. its level unloaded). Logged once per function");
}

bool EngineBridge::IsOnGameThread() const {
    DWORD id = m_gameThreadId.load();
    return id != 0 && id == GetCurrentThreadId();
}

void EngineBridge::QueueGameThreadTask(std::function<void()> task) {
    std::lock_guard<std::mutex> lk(m_queueMutex);
    if (m_queue.size() < 4096) m_queue.push_back(std::move(task));
}

double EngineBridge::MsSinceLastTick() const {
    double last = m_lastTickMs.load();
    return last <= 0.0 ? 1e9 : NowMs() - last;
}

std::string EngineBridge::StreamingPendingLevel() {
    UObject* wi = WorldInfo();
    if (!wi) return {};
    auto& levels = Field<TArray<UObject*>>(wi, WorldInfo_StreamingLevels);
    for (int i = 0; levels.Data && i < levels.Count && i < 512; ++i)
        if (UObject* l = levels.Data[i])
            if (Field<uint32_t>(l, LevelStreaming_Flags) & LevelStreaming_bHasLoadRequestPending)
                return FNameToString(Field<FNameRaw>(l, LevelStreaming_PackageName));
    return {};
}

static UObject* FindStreamingLevel(const EngineBridge& eb, UObject* wi, const std::string& package) {
    if (!wi || package.empty()) return nullptr;
    auto& levels = Field<TArray<UObject*>>(wi, WorldInfo_StreamingLevels);
    for (int i = 0; levels.Data && i < levels.Count && i < 512; ++i) {
        UObject* l = levels.Data[i];
        if (!l) continue;
        const std::string n = eb.FNameToString(Field<FNameRaw>(l, LevelStreaming_PackageName));
        if (n.size() != package.size()) continue;
        bool same = true;
        for (size_t k = 0; k < n.size() && same; ++k) same = std::tolower(static_cast<unsigned char>(n[k])) == std::tolower(static_cast<unsigned char>(package[k]));
        if (same) return l;
    }
    return nullptr;
}

int EngineBridge::StreamingLevelState(const std::string& package) {
    UObject* l = FindStreamingLevel(*this, WorldInfo(), package);
    if (!l) return -1;
    const uint32_t f = Field<uint32_t>(l, LevelStreaming_Flags);
    if (!Field<UObject*>(l, LevelStreaming_LoadedLevel)) return 0;
    return ((f & LevelStreaming_bIsVisible) && !(f & LevelStreaming_bHasLoadRequestPending)) ? 2 : 1;
}

bool EngineBridge::StreamingLevelName(const std::string& package, FNameRaw& out) {
    UObject* l = FindStreamingLevel(*this, WorldInfo(), package);
    if (!l) return false;
    out = Field<FNameRaw>(l, LevelStreaming_PackageName);
    return true;
}

double EngineBridge::MsSinceGameThread() const {
    double t = m_gameThreadSinceMs.load();
    return t <= 0.0 ? 1e9 : NowMs() - t;
}

void EngineBridge::OnPlayerTick(UObject* pc, float deltaSeconds) {
    if (m_inTick) return;                       // PlayerTick re-entered from our own calls
    if (m_gameThreadId.load() == 0) {
        m_gameThreadId.store(GetCurrentThreadId());
        m_gameThreadSinceMs.store(NowMs());
        SetThreadTag('G');
        CrashDump::NoteThread("game");   // v0.18.6 (T1.3): its stack goes to <Mod>.stall.txt on a stall
        Log("EngineBridge: game thread identified (tid " + std::to_string(GetCurrentThreadId()) + ")");
    } else if (m_gameThreadId.load() != GetCurrentThreadId()) {
        return;                                 // never run engine work on another thread
    }
    m_inTick = true;
    m_pc = pc;
    m_pcIndex = pc ? Field<int32_t>(pc, Object_Index) : -1;   // v0.21.423
    m_publishedGameMode.store(CurrentGameMode());
    m_deltaSeconds = (deltaSeconds > 0.0f && deltaSeconds < 1.0f) ? deltaSeconds : 0.016f;
    try {
        const double tickStart = NowMs();
        RunGameThreadTick();
        GameLayer::NoteTickCost(NowMs() - tickStart);
    } catch (const std::exception& e) {
        Log(std::string("EngineBridge: exception in game-thread tick: ") + e.what());
    } catch (...) {
        Log("EngineBridge: unknown exception in game-thread tick");
    }
    m_lastTickMs.store(NowMs());
    m_inTick = false;
}

void EngineBridge::QueueAfterTick(std::function<void()> task) {
    if (!IsOnGameThread() || m_afterTick.size() >= 16) return;
    m_afterTick.push_back(std::move(task));
}

void EngineBridge::OnAfterPlayerTick() {
    if (m_afterTick.empty() || m_inTick || !IsOnGameThread()) return;
    std::vector<std::function<void()>> tasks;
    tasks.swap(m_afterTick);
    m_inTick = true;                            // our own calls below must not run a tick
    for (auto& t : tasks) {
        try { t(); } catch (...) { Log("EngineBridge: exception in an after-tick task"); }
    }
    m_inTick = false;
}

void EngineBridge::SetPeWatch(bool on) { EngineHook::g_peWatch.store(on); if (on) m_peWatchCounts.clear(); }

// Probe (convwatch): which script events run around the conversation wheel. Logs each distinct
// class.function a few times. Called from the ProcessEvent hook only while watching.
void EngineBridge::OnPeWatch(UObject* object, UFunction* function) {
    if (!IsOnGameThread()) return;
    static const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    const char* fn = FastNameOf(function, base);
    if (!fn || !*fn || strcmp(fn, "PlayerTick") == 0) return;
    const char* cls = Name(ClassOf(object));
    if (!cls) return;
    const bool convClass = strstr(cls, "Conversation") || strncmp(cls, "BioSFHandler", 12) == 0 || strstr(cls, "GFx") ||
                           strstr(cls, "GUI");
    const bool convFn = strstr(fn, "Reply") || strstr(fn, "Entry") || strstr(fn, "Interrupt") || strstr(fn, "Conv");
    if (!convClass && !convFn) return;
    std::string key = std::string(cls) + "." + fn;
    int& n = m_peWatchCounts[key];
    if (++n > 3) return;
    Log("EngineBridge: event " + key + (m_inTick ? " (inside our tick)" : "") + (n == 3 ? " (further calls not logged)" : ""));
}

// v0.13.0 (stage 9 §3 loadouts, §4 shops): functrace. Logs each distinct Class.Function (with the object)
// the first time the hook sees it, outside our own tick; counts every call for the summary.
void EngineBridge::StartFuncTrace(double seconds, const std::string& filter) {
    if (!IsOnGameThread()) return;
    m_traceCounts.clear();
    m_traceCalls = 0;
    m_traceFilter = filter;
    for (auto& c : m_traceFilter) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    m_traceUntilMs = NowMs() + seconds * 1000.0;
    EngineHook::g_funcTrace.store(true);
    Log("EngineBridge: functrace for " + std::to_string(static_cast<int>(seconds)) + " s" +
        (m_traceFilter.empty() ? std::string(" (everything)") : " (filter '" + m_traceFilter + "')"));
}

void EngineBridge::OnFuncTrace(UObject* object, UFunction* function) {
    if (!IsOnGameThread() || m_inTick || m_traceUntilMs <= 0) return;
    static const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    const char* fn = FastNameOf(function, base);
    if (!fn || !*fn || strcmp(fn, "PlayerTick") == 0) return;
    const char* cls = Name(ClassOf(object));
    if (!cls) return;
    std::string key = std::string(cls) + "." + fn;
    auto it = m_traceCounts.find(key);
    if (it != m_traceCounts.end()) { ++it->second; ++m_traceCalls; return; }
    if (!m_traceFilter.empty()) {
        std::string low = key;
        for (auto& c : low) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
        if (low.find(m_traceFilter) == std::string::npos) return;
    }
    if (m_traceCounts.size() >= 3000) return;
    m_traceCounts.emplace(key, 1u);
    ++m_traceCalls;
    Log("EngineBridge: functrace " + key + " on " + NameWithNumber(object));
}

void EngineBridge::FuncTraceTick() {
    if (m_traceUntilMs <= 0 || NowMs() < m_traceUntilMs) return;
    EngineHook::g_funcTrace.store(false);
    m_traceUntilMs = 0;
    std::vector<std::pair<std::string, uint32_t>> top(m_traceCounts.begin(), m_traceCounts.end());
    std::sort(top.begin(), top.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
    std::string most;
    for (size_t i = 0; i < top.size() && i < 15; ++i) most += (i ? ", " : "") + top[i].first + " x" + std::to_string(top[i].second);
    Log("EngineBridge: functrace done: " + std::to_string(m_traceCounts.size()) + " distinct functions, " +
        std::to_string(m_traceCalls) + " calls; most called: " + (most.empty() ? std::string("none") : most));
}

void EngineBridge::RefreshContext() {
    if (!m_liveCheckRetested) {                 // v0.18.0: once, on the game thread, with the startup packages loaded
        TArray<UObject*>* objs = GObjects();
        if (objs && objs->Count > 20000) {
            m_liveCheckRetested = true;
            CheckObjectIndexLayout();
        }
    }
    UObject* wi = m_pc ? Field<UObject*>(m_pc, Actor_WorldInfo) : nullptr;
    // v0.18.14 (K1): a reload of the same map can put the new WorldInfo at the old one's address (000268: a new GRI,
    // the same WorldInfo pointer and map name), so the pointer alone missed a new world and clients were never sent
    // along. A new world is also one whose WorldInfo has another GObjects slot, another GRI, or a clock that started again.
    int32_t wiIndex = -1;
    UObject* wiGri = nullptr;
    float wiClock = 0.0f;
    if (wi) {
        wiIndex = Field<int32_t>(wi, Object_Index);
        wiGri = Field<UObject*>(wi, WorldInfo_GRI);
        wiClock = Field<float>(wi, WorldInfo_RealTimeSeconds);
    }
    const char* sameAddressWhy = nullptr;
    if (wi && wi == m_worldInfo) {
        if (wiIndex != m_worldInfoIndex) sameAddressWhy = "its object slot changed";
        else if (wiGri && m_worldGri && wiGri != m_worldGri) sameAddressWhy = "a new game replication info";
        else if (wiClock + 1.0f < m_worldClock) sameAddressWhy = "its clock started again";
    }
    if (wi != m_worldInfo || sameAddressWhy) {
        m_worldInfo = wi;
        ++m_worldEpoch;
        m_lastMapQueryMs = 0.0;
        m_mapName = "None";
        m_inMission = false;
        m_worldStartMs = NowMs();
        m_settlePawn = nullptr;
        m_settled = false;
        m_worldGri = nullptr;
        if (sameAddressWhy)
            Log("EngineBridge: new world at the old WorldInfo's address (" + std::string(sameAddressWhy) + "; epoch " +
                std::to_string(m_worldEpoch) + ")");
        else
            LogDebug("EngineBridge: new world (epoch " + std::to_string(m_worldEpoch) + ")");
    }
    m_worldInfoIndex = wiIndex;
    if (wiGri) m_worldGri = wiGri;   // the last one seen: a new world's WorldInfo starts without one
    m_worldClock = wiClock;
    if (!m_settled && m_worldInfo) {
        const double t = NowMs();
        APawn* pawn = PlayerPawn();
        if (pawn != m_settlePawn) { m_settlePawn = pawn; m_settlePawnSinceMs = t; }
        if (pawn && m_mapName != "None" && t - m_worldStartMs >= 8000.0 && t - m_settlePawnSinceMs >= 3000.0) {
            m_settled = true;
            Log("EngineBridge: world settled on '" + m_mapName + "' (" + NameWithNumber(pawn) + ")");
        }
    }

    RefreshGameHooks();   // v0.16.0: the game layer resolves what its ProcessEvent detour watches

    const double now = NowMs();
    if (m_worldInfo && now - m_lastMapQueryMs > 1000.0) {
        m_lastMapQueryMs = now;
        std::string map = QueryMapName();
        if (!map.empty() && map != m_mapName) {
            Log("EngineBridge: map is now '" + map + "'");
            // Stage 3 run 1: `open BioP_Cat001` from BioP_Nor kept the same WorldInfo address, so
            // the client never saw a new world: no settle wait, stale pawn pointers, possession of
            // a companion still parked off-map. A different map is always a new world.
            if (m_mapName != "None") {
                ++m_worldEpoch;
                m_inMission = false;
                m_worldStartMs = now;
                m_settlePawn = nullptr;
                m_settled = false;
                Log("EngineBridge: new world (map changed; epoch " + std::to_string(m_worldEpoch) + ")");
            }
            m_mapName = map;
        }
        m_inMission = DetectInMission();   // v0.16.0: per game (map lists, player pawn class)
    }
}

void EngineBridge::RunGameThreadTick() {
    m_trace = TickTrace{};                    // v0.21.257
    RefreshContext();
    Gamepad::Get().Poll();                    // v0.6.0: controller state for this frame's mod actions
    GameLayer::PreTick();                     // before any handler looks up pawns this frame (ME3: pawn cache)
    NetManager::Get().Pump();
    SteamService::TickTimes steam;
    SteamService::Get().Tick(NowMs(), &steam);   // v0.12.0: Steam callbacks when no Steam session pumps them, friends list
    m_trace.Part("Steam callbacks", steam.callbacksMs);
    m_trace.Part("Steam friends list", steam.friendsMs);
    FuncTraceTick();                          // v0.13.0 probe functrace: ends the trace on time

    std::vector<std::function<void()>> tasks;
    {
        std::lock_guard<std::mutex> lk(m_queueMutex);
        tasks.swap(m_queue);
    }
    for (auto& t : tasks) {
        if (!t) continue;
        const double t0 = NowMs();
        try { t(); }
        catch (const std::exception& e) { Log(std::string("EngineBridge: task threw: ") + e.what()); }
        ++m_trace.tasks;
        m_trace.taskMs = std::max(m_trace.taskMs, NowMs() - t0);
    }

    GameLayer::Tick();                        // v0.16.0: every module of the game layer, in its order
    GameState::Get().PublishFromGameThread();
}

APawn* EngineBridge::PlayerPawn() const {
    UObject* pc = PC();
    return pc ? Field<APawn*>(pc, Controller_Pawn) : nullptr;
}

bool EngineBridge::InGame() const {
    APawn* p = PlayerPawn();
    return m_worldInfo != nullptr && p != nullptr && !IsPendingKill(p);
}

// ===========================================================================
// Names & objects
// ===========================================================================
const char* EngineBridge::Name(const UObject* obj) const {
    if (!obj) return "None";
    if (!IsLiveObject(obj)) return "None";   // v0.18.0: never read the name of a freed object
    static const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    const char* s = FastNameOf(obj, base);
    return (s && *s) ? s : "None";
}

std::string EngineBridge::FNameToString(const FNameRaw& n) const {
    static const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    const uint32_t chunk = n.Index >> 29;
    const uint32_t offset = n.Index & 0x1FFFFFFFu;
    if (chunk >= 8) return "None";
    auto** pools = reinterpret_cast<uint8_t**>(base + RVA_GNames);
    if (!IsValidReadPtr(pools + chunk) || !pools[chunk]) return "None";
    const char* s = reinterpret_cast<const char*>(pools[chunk] + offset + 12);
    if (!IsValidReadPtr(s, 1)) return "None";
    std::string out(s);
    if (n.Number > 0) out += "_" + std::to_string(n.Number - 1);   // UE3 display convention
    return out;
}

// v0.16.5 (ME1's AbilityEnable takes the FName 'All'): walk the name pools for an existing name. A pool is a run of
// SFXNameEntry {packed index (Offset:20, Length:9, Flags:3), HashNext pointer, chars}; an entry takes 13 + Length bytes
// (ANSI) (LExSDKv2 Common.cpp, SFXNameEntry::NextInPool). Same layout in all three games.
// v0.18.37 (ME3 QA 000511, probe namewalk): the run is not unbroken. In ME3's pool 1 the walk stopped at +0xff544 on a
// "length 0" that was the last 4 bytes of a live entry's HashNext (the real header sat 8 bytes earlier, then
// "mouthShape_pinchedSides"), and every name after it (ChaseStarted at +0x11fdbd) was missed. So the walk now checks each
// entry (length 1-511, ANSI flags 0, a pointer-shaped HashNext, printable chars, the NUL) and, at a bad one, searches the
// pool's committed memory forward for the next good entry, from just after the last good header. Every entry read goes into
// an index, and each pool's walk resumes where it ended (names are only appended), so a lookup costs only the new names;
// after a miss the pools are walked again at most every 2 s. The first resyncs are logged with the bytes around them.
// v0.18.38 (000518's resync lines): the cause was wide entries. A wide (flags 0x02, UTF-16: the DLC names) entry is
// 12 + 2 * Length + 2 bytes (a two-byte NUL), and the old walk counted 13 + 2 * Length, a byte short each time (pool 1
// +0xfeb75: wide, length 28, next entry 70 bytes on). Other flag bits are allowed (pool 0's "None" at +0x0 has flags 4).
// A zero header word ends a pool (past pool 0's names at +0x101e7a lies other data: 000518's resync found 'U81' entries
// there); any other bad entry is searched past within 4 KB.
namespace {
struct NameWalkState {
    std::mutex mutex;
    std::unordered_map<std::string, Sdk::FNameRaw> index;
    uint64_t lastWalkMs = 0;                            // GetTickCount64 of the last walk after a miss
    uint8_t* poolBase[8] = {};
    size_t resume[8] = {};                              // offset of the first entry not read yet
    int resyncLogs = 0;
};
NameWalkState& NameWalk() { static NameWalkState s; return s; }

// bytes from p that are committed and readable, through consecutive regions
size_t CommittedFrom(const uint8_t* p) {
    size_t total = 0;
    for (int i = 0; i < 64; ++i) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(p + total, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) break;
        if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) break;
        if (!(mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE)))
            break;
        const size_t run = static_cast<const uint8_t*>(mbi.BaseAddress) + mbi.RegionSize - (p + total);
        total += run;
    }
    return total;
}

// the size of a well-formed entry at e (with `room` readable bytes from e), or 0; wide = a UTF-16 entry
size_t GoodEntryAt(const uint8_t* e, size_t room, bool* wideOut = nullptr) {
    if (room < 14) return 0;
    const uint32_t packed = *reinterpret_cast<const uint32_t*>(e);
    const uint32_t len = (packed >> 20) & 0x1FF;
    const bool wide = (((packed >> 29) & 0x7) & 0x02) != 0;
    const size_t size = wide ? 14 + 2 * static_cast<size_t>(len) : 13 + static_cast<size_t>(len);
    if (len == 0 || room < size) return 0;
    uint64_t next;
    memcpy(&next, e + 4, 8);
    if (next != 0 && (next >> 48 != 0 || next < 0x10000)) return 0;
    if (wide) {
        for (uint32_t i = 0; i < len; ++i) {
            uint16_t c;
            memcpy(&c, e + 12 + 2 * i, 2);
            if (c < 0x20) return 0;
        }
        if (e[12 + 2 * len] != 0 || e[13 + 2 * len] != 0) return 0;
    } else {
        for (uint32_t i = 0; i < len; ++i) {
            const uint8_t c = e[12 + i];
            if (c < 0x20 || c > 0x7E) return 0;
        }
        if (e[12 + len] != 0) return 0;
    }
    if (wideOut) *wideOut = wide;
    return size;
}

std::string HexOff(size_t v) { char b[32]; snprintf(b, sizeof(b), "+0x%zx", v); return b; }

std::string HexAt(const uint8_t* p, size_t n) {
    static const char* d = "0123456789abcdef";
    std::string s;
    for (size_t i = 0; i < n; ++i) { s += d[p[i] >> 4]; s += d[p[i] & 15]; if ((i & 3) == 3 && i + 1 < n) s += ' '; }
    return s;
}

// reads pool `chunk` from its resume point to the end of its committed memory, adding every good entry to the index
void WalkPool(NameWalkState& w, uint32_t chunk, uint8_t* pool) {
    if (w.poolBase[chunk] != pool) { w.poolBase[chunk] = pool; w.resume[chunk] = 0; }
    const size_t size = CommittedFrom(pool);
    size_t at = w.resume[chunk];
    size_t lastGoodEnd = at;
    while (at + 14 <= size) {
        bool wide = false;
        const size_t n = GoodEntryAt(pool + at, size - at, &wide);
        if (n) {
            if (!wide) {                                  // our lookups are ANSI; a wide entry is only stepped over
                Sdk::FNameRaw f{};
                f.Index = (chunk << 29) | static_cast<uint32_t>(at);
                f.Number = 0;
                w.index.emplace(reinterpret_cast<const char*>(pool + at + 12), f);   // the first of two equal names wins
            }
            at += n;
            lastGoodEnd = at;
            continue;
        }
        if (*reinterpret_cast<const uint32_t*>(pool + at) == 0) break;   // the pool's end
        // a bad entry: search forward a little, from just after the last good header's first char
        const size_t from = lastGoodEnd >= 13 ? lastGoodEnd - 12 : 0;
        const size_t limit = std::min(size, at + 4096);
        size_t found = 0;
        bool ok = false;
        for (size_t p = std::max(from, at > 64 ? at - 64 : size_t(0)); p + 14 <= limit; ++p) {
            if (p < from || p == at) continue;
            if (p + 8 <= size && *reinterpret_cast<const uint64_t*>(pool + p) == 0) { p += 4; continue; }   // zeros: no header starts in the first 5
            if (pool[p + 3] == 0 && pool[p + 2] < 0x10) continue;   // length bits 20-28 zero: no entry here
            const size_t n1 = GoodEntryAt(pool + p, size - p);
            if (n1 && GoodEntryAt(pool + p + n1, size - p - n1)) { found = p; ok = true; break; }   // two good entries in a row
        }
        if (!ok) break;
        if (w.resyncLogs < 12) {
            ++w.resyncLogs;
            const size_t before = at >= 16 ? 16 : at;
            Log("EngineBridge: FindName: pool " + std::to_string(chunk) + ": no entry at " + HexOff(at) + " (bytes before: " +
                HexAt(pool + at - before, before) + "; there: " + HexAt(pool + at, std::min<size_t>(16, size - at)) +
                "); next entry at " + HexOff(found) + " '" + std::string(reinterpret_cast<const char*>(pool + found + 12)) + "'");
        }
        at = found;
    }
    w.resume[chunk] = lastGoodEnd;
}
}  // namespace

bool EngineBridge::FindName(const char* s, FNameRaw& out) {
    NameWalkState& w = NameWalk();
    std::lock_guard<std::mutex> lk(w.mutex);
    auto hit = [&]() -> bool {
        auto it = w.index.find(s);
        if (it == w.index.end()) return false;
        if (FNameToString(it->second) != s) { w.index.erase(it); return false; }   // never hand out a name that reads back wrong
        out = it->second;
        return true;
    };
    if (hit()) return true;
    const uint64_t now = GetTickCount64();
    if (w.lastWalkMs && now - w.lastWalkMs < 2000) return false;   // walked < 2 s ago: the index is current enough
    w.lastWalkMs = now;
    static const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    auto** pools = reinterpret_cast<uint8_t**>(base + RVA_GNames);
    for (uint32_t chunk = 0; chunk < 8; ++chunk) {
        if (!IsValidReadPtr(pools + chunk)) break;
        uint8_t* pool = pools[chunk];
        if (!pool || !IsValidReadPtr(pool, 16)) continue;
        WalkPool(w, chunk, pool);
    }
    return hit();
}

std::string EngineBridge::NameWithNumber(const UObject* obj) const {
    if (!obj || !IsLiveObject(obj)) return "None";   // v0.18.4 (WORKLIST_2026-10-20d S1.1): never read a freed object
    return FNameToString(Field<FNameRaw>(obj, Object_Name));
}

std::string EngineBridge::FullPath(const UObject* obj, int maxDepth) const {
    if (!obj || !IsLiveObject(obj)) return "None";
    std::string path = NameWithNumber(obj);
    const UObject* outer = Field<UObject*>(obj, Object_Outer);
    for (int d = 0; outer && d < maxDepth; ++d) {
        // v0.21.25 (ME1 QA 001452: a client crashed at FullPath+0x254 reading 0xffffffffffffffff, from PortScenes::ScanSlice, while
        // Normandy rooms loaded and unloaded): an outer freed under a live object is no longer read
        if (!IsLiveObject(outer)) { path = "?." + path; break; }
        path = NameWithNumber(outer) + "." + path;
        outer = Field<UObject*>(outer, Object_Outer);
    }
    return path;
}

// v0.18.4 (WORKLIST_2026-10-20d S1.1, Player 2's crash 20:43:02): HotbarSync's cached power wheel had been freed by a
// HUD rebuild around a cutscene, and IsPendingKill/IsA read its memory (0xffffffffffffffff). A freed object (its
// GObjects slot no longer holds it, IsLiveObject) now counts as pending kill and is never anything (IsA false), so a
// module's cached pointer is safe to test with these two.
bool EngineBridge::IsPendingKill(const UObject* obj) const {
    return !obj || !IsLiveObject(obj) || (Field<uint64_t>(obj, Object_ObjectFlags) & RF_PendingKill) != 0;
}

bool EngineBridge::IsA(const UObject* obj, const UClass* cls) const {
    if (!obj || !cls || !IsLiveObject(obj)) return false;
    const UClass* c = ClassOf(obj);
    for (int depth = 0; c && depth < 64; ++depth) {
        if (c == cls) return true;
        c = SuperClassOf(c);   // v0.21.336 (E4681-1)
    }
    return false;
}

bool EngineBridge::IsA(const UObject* obj, const char* className) {
    return IsA(obj, FindClass(className));
}

// v0.21.189 (me3-qa 004235): a class that isn't loaded, asked for all the time, rebuilt the whole index every 5 s. Which classes and
// functions are loaded, as one number (slot, address and name of each); the same number means the index has nothing new to find.
uint64_t EngineBridge::ClassesFingerprint() {
    const TArray<UObject*>* objs = GObjects();
    if (!objs || objs->Count <= 0 || !objs->Data) return 0;
    const UClass* classClass = nullptr;
    const UClass* functionClass = nullptr;
    uint64_t sum = 1;
    for (int32_t i = 0; i < objs->Count; ++i) {
        const UObject* o = objs->Data[i];
        if (!o) continue;
        const UClass* c = ClassOf(o);
        if (!c) continue;
        if (!classClass || !functionClass) {
            const char* cn = Name(c);
            if (!classClass && strcmp(cn, "Class") == 0) classClass = c;
            if (!functionClass && strcmp(cn, "Function") == 0) functionClass = c;
        }
        if (c != classClass && c != functionClass) continue;
        uint64_t x = reinterpret_cast<uintptr_t>(o) ^ (static_cast<uint64_t>(i) << 40) ^ (reinterpret_cast<uintptr_t>(Name(o)) << 17);
        x = (x ^ (x >> 31)) * 0x9E3779B97F4A7C15ull;
        sum += x ^ (x >> 29);
    }
    m_indexSeen.assign(objs->Data, objs->Data + objs->Count);
    m_classClass = classClass;
    m_functionClass = functionClass;
    m_indexFullMs = NowMs();
    return sum;
}

// v0.21.192 (me2-code's proposal; me2-qa 004247: 5 to 12 ms every 5 s for one class that mission never loads): only the slots that changed
// since the last look are read. A new object at a freed one's slot and address isn't seen: hence the full fingerprint every 30 s.
bool EngineBridge::ClassInChangedSlot() {
    const TArray<UObject*>* objs = GObjects();
    if (!objs || !objs->Data || !m_classClass || !m_functionClass) return true;
    if (m_indexSeen.size() < static_cast<size_t>(objs->Count)) m_indexSeen.resize(static_cast<size_t>(objs->Count), nullptr);
    for (int32_t i = 0; i < objs->Count; ++i) {
        const UObject* o = objs->Data[i];
        if (m_indexSeen[static_cast<size_t>(i)] == o) continue;
        m_indexSeen[static_cast<size_t>(i)] = o;
        if (!o) continue;
        const UClass* c = ClassOf(o);
        if (c == m_classClass || c == m_functionClass) return true;   // the full look follows and takes every slot anew
    }
    return false;
}

void EngineBridge::RefreshObjectIndex(const char* missing) {
    const double t0 = NowMs();
    const bool indexed = m_indexPrint != 0 && !m_classIndex.empty() && !m_funcIndex.empty();
    const bool quick = indexed && t0 - m_indexFullMs < 30000.0 && !ClassInChangedSlot();   // v0.21.192
    const uint64_t print = quick ? m_indexPrint : ClassesFingerprint();
    if (indexed && print == m_indexPrint) {
        m_lastIndexBuildMs = t0;
        ++m_indexSame;
    } else {
        RebuildObjectIndex();
        m_indexPrint = print;
        ++m_indexBuilds;
    }
    const double t1 = NowMs();
    m_indexWorstMs = std::max(m_indexWorstMs, t1 - t0);
    static int s_slowLooks = 0;   // ME3 v0.21.226 (me3-qa 004478: op scans of 174 and 191 ms; was it this look inside them?)
    if (t1 - t0 >= 40.0 && s_slowLooks++ < 40) {
        char slow[256];
        snprintf(slow, sizeof(slow), "EngineBridge: the look for %s, not in the class index, took %.1f ms (%s)", missing, t1 - t0,
                 m_lastIndexBuildMs == t0 ? (quick ? "changed slots only" : "all objects, nothing new") : "index built again");
        Log(slow);
    }
    if (t1 - m_indexLogMs < 60000.0) return;
    char line[256];
    snprintf(line, sizeof(line), "EngineBridge: names not in the class index since the last such line: %d looks with nothing new loaded, %d rebuilds, worst %.1f ms; the last one: %s",
             m_indexSame, m_indexBuilds, m_indexWorstMs, missing);
    Log(line);
    m_indexLogMs = t1;
    m_indexSame = m_indexBuilds = 0;
    m_indexWorstMs = 0;
}

// One pass over GObjects indexes every UClass by name and every UFunction by
// "OwnerClass.Function". Lookups are then hash lookups; a miss triggers a rebuild at most
// every 5 s (packages can stream in during play).
void EngineBridge::RebuildObjectIndex() {
    m_classIndex.clear();
    m_funcIndex.clear();
    m_indexPrint = 0;   // v0.21.189: RefreshObjectIndex sets it again
    TArray<UObject*>* objs = GObjects();
    if (!objs || objs->Count <= 0 || !objs->Data) return;
    UClass* classClass = nullptr;
    UClass* functionClass = nullptr;
    for (int32_t i = 0; i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o) continue;
        UClass* c = ClassOf(o);
        if (!c) continue;
        if (!classClass || !functionClass) {
            const char* cn = Name(c);
            if (!classClass && strcmp(cn, "Class") == 0) classClass = c;
            if (!functionClass && strcmp(cn, "Function") == 0) functionClass = c;
        }
        if (c == classClass) {
            // v0.18.12 (WORKLIST_2026-10-23c G1): a class reloaded in the same session (a seek-free power package after an
            // in-game reload) can sit twice in GObjects for a while; the one not pending kill wins
            auto [at, added] = m_classIndex.emplace(Name(o), IndexedClass{ o, i });
            if (!added && IsPendingKill(at->second.cls) && !IsPendingKill(o)) at->second = IndexedClass{ o, i };
        } else if (c == functionClass) {
            UObject* outer = Field<UObject*>(o, Object_Outer);
            if (outer) m_funcIndex.emplace(std::string(Name(outer)) + "." + Name(o), o);
        }
    }
    m_lastIndexBuildMs = NowMs();
    LogDebug("EngineBridge: indexed " + std::to_string(m_classIndex.size()) + " classes, " +
             std::to_string(m_funcIndex.size()) + " functions");
}

UClass* EngineBridge::FindClass(const char* className) {
    auto it = m_classIndex.find(className);
    // v0.18.12 (WORKLIST_2026-10-23c G1: every in-game reload refunded the squadmates' own powers): the index kept the power
    // classes of the world before an in-game reload, which the reload freed and loaded again; a class that is gone (or whose
    // slot now holds another object) rebuilds the index at once
    // v0.18.13 (WORKLIST_2026-10-24 J1: v0.18.12's check read the freed class itself and crashed when its memory was gone):
    // an entry is tested through its GObjects slot only; once the slot still holds it, it is live and its name can be read
    if (it != m_classIndex.end() && IsLiveAt(it->second.cls, it->second.index) && strcmp(Name(it->second.cls), className) == 0)
        return it->second.cls;
    if (it != m_classIndex.end()) {
        if (m_staleClassLogs < 10) { ++m_staleClassLogs; Log(std::string("EngineBridge: the class ") + className + " was freed since the class index was built; indexing again"); }
        RebuildObjectIndex();
        it = m_classIndex.find(className);
        return it != m_classIndex.end() && IsLiveAt(it->second.cls, it->second.index) ? it->second.cls : nullptr;
    }
    if (NowMs() - m_lastIndexBuildMs > 5000.0) {
        RefreshObjectIndex(className);
        it = m_classIndex.find(className);
        if (it != m_classIndex.end()) return it->second.cls;
    }
    return nullptr;
}

UFunction* EngineBridge::FindFunction(const char* functionName, const char* ownerClass) {
    std::string key = std::string(ownerClass) + "." + functionName;
    auto it = m_funcIndex.find(key);
    if (it != m_funcIndex.end()) return it->second;
    if (NowMs() - m_lastIndexBuildMs > 5000.0) {
        RefreshObjectIndex(key.c_str());
        it = m_funcIndex.find(key);
        if (it != m_funcIndex.end()) return it->second;
    }
    return nullptr;
}

bool EngineBridge::Call(UObject* target, UFunction* fn, void* parms) {
    if (!target || !fn) return false;
    if (!IsOnGameThread()) {
        std::string key = std::string("offthread:") + Name(fn);
        if (!m_warnedOnce[key]) {
            m_warnedOnce[key] = true;
            Log(std::string("EngineBridge: refused off-game-thread call to ") + Name(fn));
        }
        return false;
    }
    // v0.18.0: a freed target or function (its package unloaded) would crash in ProcessEvent.
    if (!IsLiveObject(fn)) {
        WarnDeadObject(fn, "a call through a function");
        m_virtualCache.clear();
        m_funcIndex.clear();                  // rebuilt at the next lookup
        return false;
    }
    if (!IsLiveObject(target)) { WarnDeadObject(target, Name(fn)); return false; }
    void** vt = Field<void**>(target, 0);
    auto pe = reinterpret_cast<EngineHook::tProcessEvent>(vt[VTable_ProcessEvent]);
    // UE3's ProcessEvent rejects any function that has a native opcode index (iNative != 0)
    // and returns without running it. Actor.SetLocation (267), SetRotation (299),
    // SetCollision (262) and Destroy (279) are such functions, so before v0.4.2 they were
    // silent no-ops (probe runs 6-10: "SetLocation refused N/N", "Destroy refused"). Clear the
    // index for the duration of the call and restore it, as UE3 SDKs do. Game thread only.
    int16_t& iNative = Field<int16_t>(fn, Function_iNative);
    const int16_t savedNative = iNative;
    if (savedNative != 0) {
        std::string key = std::string("inative:") + Name(fn);
        if (!m_warnedOnce[key]) {
            m_warnedOnce[key] = true;
            Log(std::string("EngineBridge: calling indexed native ") + Name(fn) + " (iNative " +
                std::to_string(savedNative) + ") with the index cleared for ProcessEvent");
        }
        iNative = 0;
    }
    // v0.21.257: both names copied first: a long call (a load, a save) can free the target or the function (me1-code)
    const FNameRaw fnName = Field<FNameRaw>(fn, Object_Name), targetName = Field<FNameRaw>(target, Object_Name);
    const double t0 = NowMs();
    pe(target, fn, parms, nullptr);
    if (savedNative != 0) iNative = savedNative;
    if (const double ms = NowMs() - t0; ms > 5.0 && ms > m_trace.callMs) {
        m_trace.callMs = ms;
        m_trace.call = FNameToString(fnName) + " on " + FNameToString(targetName);
    }
    return true;
}

// Resolves `fnName` the way UE3's FindFunctionChecked does: starting at the target's own
// class and walking up, so script overrides (e.g. SFXAI_Core.EnableAI) are honoured.
// Calling the base UFunction directly (as v0.3.x did) would skip every override.
bool EngineBridge::Call(UObject* target, const char* fnName, const char* ownerClass, void* parms) {
    if (!target) return false;
    if (!IsLiveObject(target)) {              // v0.18.0 (client dumps 2026-10-18: ApplyDoors on a freed door)
        WarnDeadObject(target, (std::string(ownerClass) + "." + fnName).c_str());
        return false;
    }
    UClass* cls = ClassOf(target);
    char keyBuf[160];
    snprintf(keyBuf, sizeof(keyBuf), "%p.%s", static_cast<void*>(cls), fnName);
    UFunction* fn = nullptr;
    auto cached = m_virtualCache.find(keyBuf);
    if (cached != m_virtualCache.end() && IsLiveObject(cached->second)) {
        fn = cached->second;
    } else {
        if (cached != m_virtualCache.end()) { m_virtualCache.clear(); m_funcIndex.clear(); }   // v0.18.0: a package unloaded
        if (m_funcIndex.empty()) RebuildObjectIndex();
        for (UClass* c = cls; c && !fn; c = SuperClassOf(c)) {
            auto it = m_funcIndex.find(std::string(Name(c)) + "." + fnName);
            if (it != m_funcIndex.end()) fn = it->second;
            if (strcmp(Name(c), ownerClass) == 0) break;
        }
        if (!fn) {
            fn = FindFunction(fnName, ownerClass);
            // ME2 v0.21.29 (me2-qa 001885: SFXPowerLevelUpHelper's Initialize/SetPawn ran on another object that had taken a freed
            // helper's address, then a call jumped into the heap): the owner class's function runs only on an object of that class;
            // on anything else ProcessEvent would write its parameters' fields into the wrong object. Refused, said once, not cached.
            if (fn && !IsA(target, ownerClass)) {
                std::string key = std::string("foreign:") + Name(cls) + ":" + ownerClass + "." + fnName;
                if (!m_warnedOnce[key]) {
                    m_warnedOnce[key] = true;
                    Log(std::string("EngineBridge: refused ") + ownerClass + "." + fnName + " on " + Name(cls) + " " + NameWithNumber(target) +
                        " (not a " + ownerClass + ": a stale or wrong object)");
                }
                return false;
            }
        }
        if (fn) m_virtualCache.emplace(keyBuf, fn);
    }
    if (!fn) {
        std::string key = std::string("missing:") + ownerClass + "." + fnName;
        if (!m_warnedOnce[key]) {
            m_warnedOnce[key] = true;
            Log(std::string("EngineBridge: function not found: ") + ownerClass + "." + fnName);
        }
        return false;
    }
    return Call(target, fn, parms);
}

std::string EngineBridge::FStringToUtf8(const FStringRaw& s) {
    if (!s.Data || s.Count <= 0 || !IsValidReadPtr(s.Data, 2)) return {};
    int len = s.Count;
    if (s.Data[len - 1] == 0) --len;
    if (len <= 0) return {};
    int bytes = WideCharToMultiByte(CP_UTF8, 0, s.Data, len, nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<size_t>(bytes), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.Data, len, out.data(), bytes, nullptr, nullptr);
    return out;
}

// ===========================================================================
// Pawns
// ===========================================================================
std::vector<APawn*> EngineBridge::CollectPawns() {
    std::vector<APawn*> out;
    if (!m_worldInfo) return out;
    APawn* p = Field<APawn*>(m_worldInfo, WorldInfo_PawnList);
    for (int guard = 0; p && guard < 1024; ++guard) {
        if (!IsPendingKill(p)) out.push_back(p);
        p = Field<APawn*>(p, Pawn_NextPawn);
    }
    return out;
}

bool EngineBridge::PossessWithPlayerController(APawn* pawn) {
    if (!PC() || !pawn) return false;
    APawn* old = PlayerPawn();
    Parms::Possess p{ pawn, 0 };
    m_lastPossessMs = NowMs();
    Call(m_pc, "Possess", "PlayerController", &p);
    const bool ok = PlayerPawn() == pawn;
    Log(std::string("EngineBridge: PlayerController.Possess(") + NameWithNumber(pawn) + ") -> " + (ok ? "OK" : "FAILED"));
    // v0.19.167 (ME2 QA 001239/001241: a Possess that fails has already unpossessed the old pawn; with no pawn, a native reading
    // Controller.Pawn+0x480 crashed the game): our PlayerController goes back on the pawn it had
    if (!ok && !PlayerPawn() && old && old != pawn && IsLiveObject(old) && !IsPendingKill(old)) {
        Parms::Possess back{ old, 0 };
        Call(m_pc, "Possess", "PlayerController", &back);
        Log(std::string("EngineBridge: the PlayerController had no pawn after that: back on ") + NameWithNumber(old) + " (" + (PlayerPawn() == old ? "OK" : "FAILED") + ")");
    }
    return ok;
}

bool EngineBridge::PossessWithController(AController* controller, APawn* pawn) {
    if (!controller || !pawn) return false;
    Parms::Possess p{ pawn, 0 };
    m_lastPossessMs = NowMs();
    Call(controller, "Possess", "Controller", &p);
    return Field<APawn*>(controller, Controller_Pawn) == pawn;
}

void EngineBridge::SetViewTarget(AActor* target) {
    if (!PC() || !target) return;
    Parms::SetViewTarget p{};
    p.NewViewTarget = target;
    Call(m_pc, "SetViewTarget", "PlayerController", &p);
}

void EngineBridge::SetInputLocked(bool locked) {
    if (!PC()) { m_inputLocked = false; return; }
    if (m_lockedPc != m_pc) { m_lockedPc = m_pc; m_inputLocked = false; }   // new controller: fresh counters
    if (locked == m_inputLocked) return;
    Parms::BoolParm p{ locked ? 1u : 0u };
    Call(m_pc, "IgnoreMoveInput", "PlayerController", &p);
    Parms::BoolParm q{ locked ? 1u : 0u };
    Call(m_pc, "IgnoreLookInput", "PlayerController", &q);
    m_inputLocked = locked;
}

bool EngineBridge::GetCameraPOV(FVector& loc, FRotator& rot, float& fov) const {
    // v0.18.8b (WORKLIST_2026-10-22c S1): a camera being replaced (claims, possession) is skipped for that frame
    if (!PC() || !IsLiveObject(m_pc)) return false;
    UObject* cam = Field<UObject*>(m_pc, PC_PlayerCamera);
    if (!cam || !IsLiveObject(cam) || IsPendingKill(cam)) return false;
    loc = Field<FVector>(cam, Camera_CameraCachePOV);
    rot = Field<FRotator>(cam, Camera_CameraCachePOV + 0x0C);
    fov = Field<float>(cam, Camera_CameraCachePOV + 0x18);
    return true;
}

void EngineBridge::SetCameraPOV(const FVector& loc, const FRotator& rot, float fov) {
    if (!PC()) return;
    UObject* cam = Field<UObject*>(m_pc, PC_PlayerCamera);
    if (!cam) return;
    Field<FVector>(cam, Camera_CameraCachePOV) = loc;
    Field<FRotator>(cam, Camera_CameraCachePOV + 0x0C) = rot;
    Field<float>(cam, Camera_CameraCachePOV + 0x18) = fov;
}

AActor* EngineBridge::GetViewTarget() {
    Parms::GetViewTarget p{ nullptr };
    return Call(PC(), "GetViewTarget", "PlayerController", &p) ? static_cast<AActor*>(p.ReturnValue) : nullptr;
}

// ===========================================================================
// Maps, console, saves
// ===========================================================================
std::string EngineBridge::QueryMapName() {
    if (!m_worldInfo) return {};
    Parms::GetMapName p{ 1, { nullptr, 0, 0 } };
    if (!Call(m_worldInfo, "GetMapName", "WorldInfo", &p)) return {};
    std::string name = FStringToUtf8(p.ReturnValue);
    if (name.empty() || name == "None" || name.find("UIWorld") != std::string::npos) return {};
    return name;
}

bool EngineBridge::ExecuteConsoleCommand(const std::wstring& cmd) {
    if (!PC()) return false;
    std::vector<wchar_t> buf(cmd.begin(), cmd.end());
    buf.push_back(L'\0');
    Parms::ConsoleCommand p{};
    p.Command = { buf.data(), static_cast<int32_t>(buf.size()), static_cast<int32_t>(buf.size()) };
    p.bWriteToLog = 1;
    std::string ascii(cmd.begin(), cmd.end());
    Log("EngineBridge: console command '" + ascii + "'");
    if (ascii == "exit" || ascii == "quit") CrashDump::NoteExiting("console 'exit'");   // v0.18.6
    return Call(m_pc, "ConsoleCommand", "PlayerController", &p);
}

std::string EngineBridge::WeaponClassName(const APawn* pawn) const {
    if (!pawn) return {};
    UObject* w = Field<UObject*>(pawn, Pawn_Weapon);
    if (!w || IsPendingKill(w)) return {};
    return Name(ClassOf(w));
}

// Case-insensitive name and path compares.
static std::string LowerAscii(std::string s) {
    for (auto& c : s) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return s;
}

UObject* EngineBridge::FindDefaultObject(const UClass* cls) {
    TArray<UObject*>* objs = GObjects();
    for (int32_t i = 0; cls && objs && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (o && ClassOf(o) == cls && strncmp(Name(o), "Default__", 9) == 0) return o;
    }
    return nullptr;
}

UObject* EngineBridge::FindObjectByPath(const std::string& path, const char* className) {
    UClass* cls = className ? FindClass(className) : nullptr;
    TArray<UObject*>* objs = GObjects();
    if (!objs || path.empty() || (className && !cls)) return nullptr;
    const std::string want = LowerAscii(path);
    const size_t dot = want.rfind('.');
    const std::string leaf = dot == std::string::npos ? want : want.substr(dot + 1);
    ClassScan is(cls);   // v0.21.189: 25 ms a search before
    for (int32_t i = 0; i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || (cls && !is.Is(o)) || IsPendingKill(o)) continue;
        if (LowerAscii(NameWithNumber(o)) != leaf) continue;           // cheap test first
        if (LowerAscii(FullPath(o, 12)) == want) return o;
    }
    return nullptr;
}

bool EngineBridge::EquipWeaponByClass(APawn* pawn, const std::string& weaponClass) {
    if (!pawn || weaponClass.empty()) return false;
    UObject* inv = Field<UObject*>(pawn, Pawn_InvManager);
    if (!inv || IsPendingKill(inv)) return false;
    UClass* weaponBase = FindClass("Weapon");
    UObject* item = Field<UObject*>(inv, InvManager_InventoryChain);
    for (int guard = 0; item && guard < 32; ++guard, item = Field<UObject*>(item, Inventory_Next)) {
        if (IsPendingKill(item) || !IsA(item, weaponBase)) continue;
        if (weaponClass != Name(ClassOf(item))) continue;
        if (Field<UObject*>(pawn, Pawn_Weapon) == item) return true;
        Parms::SetCurrentWeapon p{ item };
        Call(inv, "SetCurrentWeapon", "InventoryManager", &p);
        return true;
    }
    return false;
}

void EngineBridge::DumpPawnsToLog() {
    UClass* pawnClass = FindClass("Pawn");
    auto describe = [this, pawnClass](UObject* p) {
        UObject* arch = Field<UObject*>(p, Object_ObjectArchetype);
        // Controller lives at a Pawn-only offset; reading it on other actors is garbage.
        AController* c = IsA(p, pawnClass) ? ControllerOf(p) : nullptr;
        FVector l = Location(p);
        char pos[96];
        snprintf(pos, sizeof(pos), "(%.0f, %.0f, %.0f)", l.X, l.Y, l.Z);
        return FullPath(p) + " | class=" + Name(ClassOf(p)) + " | tag=" + FNameToString(TagOf(p)) +
               " | archetype=" + (arch ? FullPath(arch, 16) : "None") + " | ctrl=" + (c ? Name(ClassOf(c)) : "None") +
               " | pos=" + pos;
    };

    auto pawns = CollectPawns();
    Log("---- Pawn dump (" + std::to_string(pawns.size()) + " in WorldInfo.PawnList, map " + m_mapName + ") ----");
    for (APawn* p : pawns) Log("  " + describe(p));

    // Second pass: every live Pawn in this world, including ones that never registered in
    // PawnList (ambient NPCs, crew, scripted characters).
    TArray<UObject*>* objs = GObjects();
    int extra = 0;
    if (pawnClass && objs) {
        for (int32_t i = 0; i < objs->Count; ++i) {
            UObject* o = objs->Data[i];
            if (!o || !IsA(o, pawnClass) || IsPendingKill(o)) continue;
            if (strncmp(Name(o), "Default__", 9) == 0) continue;
            if (Field<UObject*>(o, Actor_WorldInfo) != m_worldInfo) continue;
            if (std::find(pawns.begin(), pawns.end(), o) != pawns.end()) continue;
            Log("  [not in PawnList] " + describe(o));
            ++extra;
        }
    }
    Log("---- " + std::to_string(extra) + " pawns outside PawnList ----");

    // Third pass: what kinds of actors exist in this world, and which character-like actors
    // are near the player (ME3 places ship crew as non-Pawn actors).
    UClass* actorClass = FindClass("Actor");
    APawn* me = PlayerPawn();
    const FVector here = me ? Location(me) : FVector();
    std::unordered_map<std::string, int> histogram;
    std::vector<std::string> nearby;
    if (actorClass && objs) {
        for (int32_t i = 0; i < objs->Count; ++i) {
            UObject* o = objs->Data[i];
            if (!o || !IsA(o, actorClass) || IsPendingKill(o)) continue;
            if (strncmp(Name(o), "Default__", 9) == 0) continue;
            if (Field<UObject*>(o, Actor_WorldInfo) != m_worldInfo) continue;
            const char* cls = Name(ClassOf(o));
            ++histogram[cls];
            const bool characterLike = strstr(cls, "Skeletal") || strstr(cls, "Pawn") || strstr(cls, "Stage") ||
                                       strstr(cls, "Char") || strstr(cls, "NPC") || strstr(cls, "Hench") ||
                                       strstr(cls, "Stunt");
            if (characterLike && me && nearby.size() < 120 && (Location(o) - here).Size() < 4000.0f)
                nearby.push_back(describe(o));
        }
    }
    std::vector<std::pair<std::string, int>> sorted(histogram.begin(), histogram.end());
    std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
    std::string line;
    for (size_t i = 0; i < sorted.size() && i < 60; ++i) line += sorted[i].first + "=" + std::to_string(sorted[i].second) + " ";
    Log("  actor classes in world: " + line);
    Log("  character-like actors within 40 m (" + std::to_string(nearby.size()) + "):");
    for (const auto& n : nearby) Log("    " + n);
    Log("---- end of pawn dump ----");
}

} // namespace ME3Coop
