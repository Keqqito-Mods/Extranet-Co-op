// v0.21.195 (me1-qa 002325/002332): what makes a played squadmate's copy draw again every 2.0 s while its player's gun is away.
// v0.21.194 took it for the squad AI cached behind BioAI_Inactive, but that controller no longer has the pawn. Probe `stancetrace on|off`
// (off unless asked) names the caller: it hooks
//   - the script entry points (UFunction.Func) of BioAiController.ReadyMode / ExploreMode, BioPawn.ReadyMode / ExploreMode and
//     BioPawnBehavior.SetActionState: their FFrame names the script function and object that called;
//   - the native code behind them, by vtable slot (read from the entry points in the dumped image: +0xb7cc9e calls [vt+0xb88],
//     +0xb75b03 calls [vt+0x698]): BioAiController.ReadyMode and BioPawnBehavior.SetActionState, for callers in the exe itself.
// Only calls that touch a copy a player plays are logged. Nothing is changed: every hook calls the game's own code with its arguments.
#include <cstdio>
#include <string>
#include <vector>

#include <windows.h>
#include <MinHook.h>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "EngineBridge.hpp"
#include "PortSquad.hpp"
#include "SdkLayout.hpp"

namespace ME3Coop {
using namespace Sdk;

std::string ScriptNowLE1();   // EngineBridgeGame.cpp: the innermost ProcessEvent, "Class.Function on Object"

namespace {
constexpr size_t kFuncPtr = 0x00F8;        // UFunction.Func (LExSDK LE1 Core_classes.h; used by Stage1Probe's `native func`)
constexpr size_t kFrameNode = 0x14, kFrameObject = 0x1C;   // FFrame (the entry points read Object at +0x1c, Code at +0x24)
constexpr size_t kVtReadyMode = 0xB88, kVtSetActionState = 0x698;
constexpr int kMaxLines = 160;

using ExecFn = void (*)(UObject*, void*, void*);
using ReadyFn = uint32_t (*)(UObject*, float);
using StateFn = uint8_t (*)(UObject*, uint8_t, float);

struct Watch { APawn* pawn; UObject* beh; UObject* ctl; UObject* old; };
std::vector<Watch> s_watch;
bool s_on = false, s_hooked = false;
int s_lines = 0;
double s_startMs = 0, s_stateMs = 0;
void* s_frame = nullptr;   // the FFrame of the hooked entry point running now (game thread only)
std::vector<void*> s_targets;
ExecFn s_execOrig[5] = {};
ReadyFn s_readyOrig = nullptr;
StateFn s_stateOrig = nullptr;

struct FrameScope {
    void* prev;
    explicit FrameScope(void* f) : prev(s_frame) { s_frame = f; }
    ~FrameScope() { s_frame = prev; }
};

std::string FromScript() {
    EngineBridge& eb = EngineBridge::Get();
    if (!s_frame) return "not from script";
    UObject* node = Field<UObject*>(s_frame, kFrameNode);
    UObject* obj = Field<UObject*>(s_frame, kFrameObject);
    return "script " + (node && eb.IsLiveObject(node) ? eb.FullPath(node) : std::string("?")) + " on " +
           (obj && eb.IsLiveObject(obj) ? eb.NameWithNumber(obj) : std::string("?"));
}
std::string Callers() {
    static const uintptr_t s_base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    static uintptr_t s_size = 0;
    if (!s_size) {
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(s_base);
        s_size = reinterpret_cast<const IMAGE_NT_HEADERS*>(s_base + dos->e_lfanew)->OptionalHeader.SizeOfImage;
    }
    void* f[16] = {};
    const USHORT n = CaptureStackBackTrace(2, 16, f, nullptr);
    std::string out;
    for (USHORT i = 0; i < n; ++i) {
        const uintptr_t a = reinterpret_cast<uintptr_t>(f[i]);
        char b[32];
        if (a >= s_base && a < s_base + s_size) snprintf(b, sizeof b, " exe+%llx", static_cast<unsigned long long>(a - s_base));
        else snprintf(b, sizeof b, " other");
        out += b;
    }
    return out;
}
bool MayLog() { return s_on && NetManager::Get().IsActive() && s_lines < kMaxLines; }
void Line(const std::string& what) {
    ++s_lines;
    Log("Probe: stancetrace: " + what + "; " + FromScript() + "; event " + ScriptNowLE1() + "; callers" + Callers() +
        (s_lines == kMaxLines ? " (the last line of this trace)" : ""));
}
const Watch* WatchOfController(UObject* c) {
    for (const Watch& w : s_watch)
        if (c && (c == w.ctl || c == w.old || Field<APawn*>(c, Controller_Pawn) == w.pawn || Field<APawn*>(c, AiController_MyBP) == w.pawn)) return &w;
    return nullptr;
}

uint32_t ReadyDetour(UObject* self, float delay) {
    if (MayLog()) {
        if (const Watch* w = WatchOfController(self)) {
            EngineBridge& eb = EngineBridge::Get();
            char d[32];
            snprintf(d, sizeof d, "%.2f", delay);
            Line("ReadyMode(" + std::string(d) + ") of " + eb.NameWithNumber(self) + (self == w->ctl ? " (its controller)" : self == w->old ? " (the cached squad AI)" : " (another controller)") +
                 " for " + eb.NameWithNumber(w->pawn));
        }
    }
    return s_readyOrig(self, delay);
}
uint8_t StateDetour(UObject* self, uint8_t state, float delay) {
    const Watch* w = nullptr;
    if (MayLog()) for (const Watch& x : s_watch) if (x.beh == self) { w = &x; break; }
    if (!w) return s_stateOrig(self, state, delay);
    const int before = Field<uint8_t>(self, PawnBehavior_ActionState);
    const uint8_t r = s_stateOrig(self, state, delay);
    char d[96];
    snprintf(d, sizeof d, "SetActionState(%u, %.2f) ", state, delay);
    Line(std::string(d) + "on " + EngineBridge::Get().NameWithNumber(w->pawn) + ": was " + std::to_string(before) + ", now " +
         std::to_string(Field<uint8_t>(self, PawnBehavior_ActionState)));
    return r;
}
// the entry points only note their frame; the native code behind them logs (an ExploreMode / BioPawn call shows as its SetActionState)
template <int K> void ExecDetour(UObject* self, void* frame, void* result) {
    FrameScope scope(frame);
    s_execOrig[K](self, frame, result);
}

bool Hook(void* target, void* detour, void** orig, const char* what) {
    if (!target) { Log(std::string("Probe: stancetrace: no address for ") + what); return false; }
    const MH_STATUS st = MH_CreateHook(target, detour, orig);
    if (st != MH_OK) { Log(std::string("Probe: stancetrace: hook of ") + what + " failed: " + std::to_string(st)); return false; }
    s_targets.push_back(target);
    return true;
}
void* Slot(UObject* o, size_t offset) { return *reinterpret_cast<void**>(*reinterpret_cast<uintptr_t*>(o) + offset); }
void* EntryOf(const char* fn, const char* cls) {
    UFunction* f = EngineBridge::Get().FindFunction(fn, cls);
    return f ? Field<void*>(f, kFuncPtr) : nullptr;
}
void InstallHooks(const Watch& w) {
    s_hooked = true;   // one try
    // both native hooks must be in place before anything is enabled: the entry points alone log nothing
    if (!Hook(Slot(w.ctl, kVtReadyMode), reinterpret_cast<void*>(&ReadyDetour), reinterpret_cast<void**>(&s_readyOrig), "ReadyMode") ||
        !Hook(Slot(w.beh, kVtSetActionState), reinterpret_cast<void*>(&StateDetour), reinterpret_cast<void**>(&s_stateOrig), "SetActionState")) {
        s_on = false;
        Log("Probe: stancetrace: off (a hook failed)");
        return;
    }
    Hook(EntryOf("ReadyMode", "BioAiController"), reinterpret_cast<void*>(&ExecDetour<0>), reinterpret_cast<void**>(&s_execOrig[0]), "script BioAiController.ReadyMode");
    Hook(EntryOf("ExploreMode", "BioAiController"), reinterpret_cast<void*>(&ExecDetour<1>), reinterpret_cast<void**>(&s_execOrig[1]), "script BioAiController.ExploreMode");
    Hook(EntryOf("ReadyMode", "BioPawn"), reinterpret_cast<void*>(&ExecDetour<2>), reinterpret_cast<void**>(&s_execOrig[2]), "script BioPawn.ReadyMode");
    Hook(EntryOf("ExploreMode", "BioPawn"), reinterpret_cast<void*>(&ExecDetour<3>), reinterpret_cast<void**>(&s_execOrig[3]), "script BioPawn.ExploreMode");
    Hook(EntryOf("SetActionState", "BioPawnBehavior"), reinterpret_cast<void*>(&ExecDetour<4>), reinterpret_cast<void**>(&s_execOrig[4]), "script SetActionState");
    for (void* t : s_targets) MH_EnableHook(t);
    Log("Probe: stancetrace: " + std::to_string(s_targets.size()) + " of 7 hooks in place");
}
std::string Short(UObject* o) { EngineBridge& eb = EngineBridge::Get(); return o && eb.IsLiveObject(o) ? eb.NameWithNumber(o) : std::string("none"); }
} // namespace

// Each tick (CopyHolsterTick): the copies players play now, with their controllers; every 2.5 s what the cached squad AI holds
void StanceTraceTick() {
    if (!s_on) return;
    EngineBridge& eb = EngineBridge::Get();
    PortSquad& sq = PortSquad::Get();
    std::vector<Watch> now;
    for (uint8_t slot = 1; slot < kMaxPlayers; ++slot) {
        if (!sq.ClaimOf(slot)) continue;
        APawn* p = sq.PawnForSlot(slot);
        if (!p || p == eb.PlayerPawn() || !eb.IsLiveObject(p) || eb.IsPendingKill(p) || !eb.IsA(p, "BioPawn")) continue;
        UObject* beh = Field<UObject*>(p, BioPawn_Behavior);
        AController* c = eb.ControllerOf(p);
        if (!beh || !eb.IsLiveObject(beh) || !eb.IsA(beh, "BioPawnBehavior") || !c || !eb.IsLiveObject(c) || !eb.IsA(c, "BioAiController")) continue;
        UObject* old = Field<UObject*>(c, AiController_OldController);
        now.push_back({ p, beh, c, old && eb.IsLiveObject(old) ? old : nullptr });
    }
    bool changed = now.size() != s_watch.size();
    for (size_t i = 0; !changed && i < now.size(); ++i)
        changed = now[i].pawn != s_watch[i].pawn || now[i].beh != s_watch[i].beh || now[i].ctl != s_watch[i].ctl || now[i].old != s_watch[i].old;
    s_watch.swap(now);
    if (!s_hooked && !s_watch.empty()) InstallHooks(s_watch[0]);
    if (!s_on) return;
    const double ms = EngineBridge::NowMs();
    if (!changed && (ms - s_stateMs < 2500.0 || ms - s_startMs > 120000.0)) return;
    s_stateMs = ms;
    for (const Watch& w : s_watch) {
        std::string old = "none";
        if (w.old) {
            old = Short(w.old) + " (Pawn " + Short(Field<UObject*>(w.old, Controller_Pawn)) + ", MyBP " + Short(Field<UObject*>(w.old, AiController_MyBP));
            if (eb.IsA(w.old, "BioAI_Henchman")) { char b[32]; snprintf(b, sizeof b, ", 2 s timer %.2f", Field<float>(w.old, Henchman_TickTimer)); old += b; }
            old += ")";
        }
        std::string others;   // any other AI controller that still names this pawn
        if (changed) {
            const TArray<UObject*>* all = eb.GObjects();
            for (int i = 0; all && i < all->Count; ++i) {
                UObject* o = all->Data[i];
                if (!o || o == w.ctl || o == w.old || !eb.IsA(o, "BioAiController")) continue;
                if (Field<APawn*>(o, Controller_Pawn) == w.pawn || Field<APawn*>(o, AiController_MyBP) == w.pawn) others += " " + eb.NameWithNumber(o);
            }
        }
        Log("Probe: stancetrace: " + Short(w.pawn) + " action state " + std::to_string(Field<uint8_t>(w.beh, PawnBehavior_ActionState)) + ", controller " + Short(w.ctl) +
            ", cached " + old + (changed ? "; other controllers naming it:" + (others.empty() ? std::string(" none") : others) : std::string()));
    }
}
void SetStanceTraceLE1(bool on) {
    s_on = on;
    s_lines = 0;
    s_watch.clear();
    s_startMs = EngineBridge::NowMs();
    s_stateMs = 0;
    if (s_hooked) for (void* t : s_targets) on ? MH_EnableHook(t) : MH_DisableHook(t);
    Log(std::string("Probe: stancetrace ") + (on ? "on: what sets a played copy's stance is logged (at most 160 calls)" : "off"));
}

} // namespace ME3Coop
