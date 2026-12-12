#include "Stage1Probe.hpp"

#include <windows.h>
#include <MinHook.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <atomic>
#include <map>
#include <sstream>
#include <vector>

#include "Core/Log.hpp"
#include "Core/GameInfo.hpp"
#include "Core/Hooks.hpp"
#include "PortGame.hpp"
#include "PortKismet.hpp"
#include "PortCensus.hpp"
#include "StoreLE1.hpp"
#include "MedigelLE1.hpp"
#include "GalaxyLE1.hpp"
#include "MakoGunnerLE1.hpp"
#include "CoverLE1.hpp"
#include "Network/NetManager.hpp"
#include "PortSquad.hpp"
#include "PortCombat.hpp"   // v0.21.192

namespace ME3Coop {
namespace PortGame {   // v0.20.49 (SquadMenuLE1.cpp)
void ProbeGearLE1(APawn* pawn, const std::string& args);
void ProbeModsLE1(APawn* pawn, const std::string& args);
void ItemPicturesProbeLE1(APawn* pawn);   // v0.21.142 (J5 makers)
void SetCopyHolsterModeLE1(bool game);    // v0.21.173
void SetCopyDrawModeLE1(bool noReady);   // v0.21.178
void SetCopyDrawGuardLE1(bool on);       // v0.21.179
void SetCopyAwayGuardLE1(bool on);       // v0.21.185
void SetCopySquadTickLE1(bool run);      // v0.21.196
void SetOwnCastAimLE1(bool on);          // v0.21.190 (PortGameLE1.cpp)
}
void SetStanceTraceLE1(bool on);   // v0.21.195 (StanceTraceLE1.cpp)
extern std::string g_mirrorTouchLet;   // v0.21.215 (EngineBridgeGame.cpp, E2450-1)
void DoorInfoLE1(const std::string& name);                            // v0.21.199 (DoorProbeLE1.cpp)
void DoorSetLE1(const std::string& name, const std::string& how);     // v0.21.199
namespace PortGame { bool IsSelfBuffLE1(const std::string& power); }   // v0.20.13 (PortGameLE1.cpp)
void PortSquadMenuProbe(const std::string& line);   // v0.21.36 (B3): src/Game/Port/PortUI.cpp
namespace PortGame { void NoteOrderTargetLE1(APawn* caster, AActor* target); }   // v0.20.20 (PortGameLE1.cpp)

using namespace Sdk;

Stage1Probe& Stage1Probe::Get() {
    static Stage1Probe instance;
    return instance;
}

// v0.21.102 (D6/D7, the cover lean: BioPawn.CanDoCoverAction, SFXGame.txt #5977, is a final native that said no to every lean
// for our possessed henchman, 001614/001616; its code isn't in the text dumps and the exe is encrypted on disk): ME2's v0.19.122
// `native image` for ME1, plus `native func <Class> <Function>`, which logs a UFunction's native code pointer (UFunction.Func +0xF8,
// LExSDK LE1 Core_classes.h) as an RVA, with its iNative and flags. Offline: disassemble those RVAs in the image with capstone.
constexpr size_t Function_Func = 0x00F8;   // void* Func (UFunction, NOT AUTO-GEN in the SDK: checked against the image here)
static void NativeProbe(const std::string& args) {
    std::istringstream in(args);
    std::string what, a, b;
    in >> what >> a >> b;
    const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    const size_t imageSize = nt->OptionalHeader.SizeOfImage;
    if (what == "image") {
        std::string sections;
        const IMAGE_SECTION_HEADER* s = IMAGE_FIRST_SECTION(nt);
        std::vector<uint8_t> img(imageSize, 0);
        size_t copied = 0;
        for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++s) {
            char name[9] = {};
            memcpy(name, s->Name, 8);
            const size_t va = s->VirtualAddress, sz = std::min<size_t>(s->Misc.VirtualSize, imageSize - va);
            char line[96];
            snprintf(line, sizeof(line), " %s@0x%zx+0x%zx", name, va, sz);
            sections += line;
            for (size_t off = 0; off < sz; off += 0x1000) {   // only committed, readable pages
                MEMORY_BASIC_INFORMATION mbi{};
                const void* at = reinterpret_cast<const void*>(base + va + off);
                const size_t n = std::min<size_t>(0x1000, sz - off);
                if (!VirtualQuery(at, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) continue;
                memcpy(img.data() + va + off, at, n);
                copied += n;
            }
        }
        memcpy(img.data(), reinterpret_cast<const void*>(base), std::min<size_t>(nt->OptionalHeader.SizeOfHeaders, imageSize));
        const std::wstring path = LogDirectory() + L"\\" + std::wstring(ME_COOP_MOD_NAME_W) + L".image.bin";
        FILE* fp = _wfopen(path.c_str(), L"wb");
        size_t wrote = 0;
        if (fp) { wrote = fwrite(img.data(), 1, img.size(), fp); fclose(fp); }
        char line[200];
        snprintf(line, sizeof(line), "Probe: native image: base 0x%llx, size 0x%zx, %zu bytes copied, %zu written to <Logs>\\%ls.image.bin; sections:",
                 static_cast<unsigned long long>(base), imageSize, copied, wrote, ME_COOP_MOD_NAME_W);
        Log(line + sections);
        return;
    }
    if (what == "func" && !a.empty() && !b.empty()) {
        EngineBridge& eb = EngineBridge::Get();
        UFunction* f = eb.FindFunction(b.c_str(), a.c_str());
        if (!f) { Log("Probe: native func: no " + a + "." + b); return; }
        const uintptr_t p = Field<uintptr_t>(f, Function_Func);
        const long long rva = (p >= base && p < base + imageSize) ? static_cast<long long>(p - base) : -1;
        char line[200];
        snprintf(line, sizeof(line), "Probe: native func %s.%s: Func RVA 0x%llx%s, iNative %d, flags 0x%08X",
                 a.c_str(), b.c_str(), rva, rva < 0 ? " (outside the image: the offset is wrong)" : "",
                 static_cast<int>(Field<int16_t>(f, Function_iNative)), Field<uint32_t>(f, Function_FunctionFlags));
        Log(line);
        return;
    }
    if (what == "vtable" && !a.empty()) {   // v0.21.103: ME2's `native vtable <a> [<b>]` (a FullPath/name fragment or Default__<Class>)
        EngineBridge& eb = EngineBridge::Get();
        auto find = [&](const std::string& filter) -> UObject* {
            TArray<UObject*>* objs = eb.GObjects();
            if (!objs || filter.empty()) return nullptr;
            std::string f = filter;
            for (char& c : f) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
            const bool wantDefault = f.rfind("default__", 0) == 0;
            for (int32_t i = 0; i < objs->Count; ++i) {
                UObject* o = objs->Data[i];
                if (!o || eb.IsPendingKill(o)) continue;
                const char* n = eb.Name(o);
                const bool isDefault = n && strncmp(n, "Default__", 9) == 0;
                if (isDefault != wantDefault) continue;
                std::string s = wantDefault ? std::string(n) : eb.FullPath(o, 12);
                for (char& c : s) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
                if (wantDefault ? s == f : s.find(f) != std::string::npos) return o;
            }
            return nullptr;
        };
        UObject* oa = find(a);
        UObject* ob = b.empty() ? nullptr : find(b);
        if (!oa || (!b.empty() && !ob)) { Log("Probe: native vtable: no object matches '" + (oa ? b : a) + "'"); return; }
        auto vt = [&](UObject* o) { return *reinterpret_cast<const uintptr_t* const*>(o); };
        const uintptr_t* va = vt(oa);
        const uintptr_t* vb = ob ? vt(ob) : nullptr;
        auto rva = [&](uintptr_t p) -> long long { return (p >= base && p < base + imageSize) ? static_cast<long long>(p - base) : -1; };
        std::string out;
        int shown = 0;
        for (int i = 0; i < 200; ++i) {
            if (!IsValidReadPtr(va + i, sizeof(uintptr_t)) || (vb && !IsValidReadPtr(vb + i, sizeof(uintptr_t)))) break;
            const uintptr_t x = va[i];
            if (rva(x) < 0) break;
            if (vb && vb[i] == x) continue;
            char e[48];
            snprintf(e, sizeof(e), " [%d]0x%llx", i, rva(x));
            out += e;
            ++shown;
        }
        char line[220];
        snprintf(line, sizeof(line), "Probe: native vtable %s (%s), vtable at RVA 0x%llx%s: %d slots%s:", eb.NameWithNumber(oa).c_str(),
                 eb.Name(eb.ClassOf(oa)), rva(reinterpret_cast<uintptr_t>(va)), ob ? (" vs " + eb.NameWithNumber(ob)).c_str() : "", shown, ob ? " that differ" : "");
        Log(line + out);
        return;
    }
    if (what == "edge") {   // v0.21.103: each squad pawn's BioPawn.CurrentEdge (+0x8BC, CanDoCoverAction's lean source) and cover bytes
        EngineBridge& eb = EngineBridge::Get();
        std::string out;
        for (APawn* p : PortGame::SquadMembers()) {
            if (!p || !eb.IsLiveObject(p) || !eb.IsA(p, "BioPawn")) continue;
            UObject* edge = Field<UObject*>(p, BioPawn_CurrentEdge);
            char e[260];
            snprintf(e, sizeof(e), " [%s: edge %s, in cover %d, type %u, action %u, lean flags 0x%X, vtable slot 99 0x%llx]", eb.NameWithNumber(p).c_str(),
                     edge && eb.IsLiveObject(edge) ? eb.NameWithNumber(edge).c_str() : "none", (Field<uint32_t>(p, BioPawn_CoverFlags) & BioPawn_bInCover) ? 1 : 0,
                     Field<uint8_t>(p, BioPawn_CoverType), Field<uint8_t>(p, BioPawn_CoverAction), Field<int32_t>(p, BioPawn_CoverLeanFlags),
                     static_cast<unsigned long long>((*reinterpret_cast<const uintptr_t* const*>(p))[99] - base));
            out += e;
            // v0.21.105 (001727: our possessed Kaidan's Owner already was our PC, still 'edge none'): the pawn tick's edge comes from its
            // SFXModule_Cover (Actor.Modules +0x70; the module's EdgeMarkers +0xAC, bEnabled/bFoundLeft/bFoundRight +0xE4 bits 1/2/4)
            const auto& mods = Field<TArray<UObject*>>(p, Actor_Modules);
            std::string ml;
            for (int32_t i = 0; mods.Data && i < mods.Count && i < 16; ++i) {
                UObject* m = mods.Data[i];
                if (!m || !eb.IsLiveObject(m)) { ml += " (dead)"; continue; }
                ml += std::string(" ") + eb.Name(eb.ClassOf(m));
                if (eb.IsA(m, "SFXModule_Cover")) {
                    const auto& em = Field<TArray<UObject*>>(m, ModuleCover_EdgeMarkers);
                    char mb[96];
                    snprintf(mb, sizeof mb, "{edges %d, flags 0x%X}", em.Count, Field<uint32_t>(m, ModuleCover_Flags));
                    ml += mb;
                }
            }
            out += "{modules" + (ml.empty() ? std::string(" none") : ml) + "}";
        }
        Log("Probe: native edge:" + (out.empty() ? std::string(" no squad pawns") : out));
        return;
    }
    Log("Probe: native image | func <Class> <Function> | vtable <object> [<object>] | edge");
}

static std::string Lower(std::string s) {
    for (char& c : s) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return s;
}

static std::string Hex(uintptr_t v) {
    char b[32];
    snprintf(b, sizeof(b), "0x%llX", static_cast<unsigned long long>(v));
    return b;
}

// LE1 game modes (SdkLayout.hpp; unverified until this probe's log confirms them).
static const char* ModeName(int m) {
    static const char* k[] = { "Default", "Vehicle", "PowerWheel", "WeaponWheel", "Command", "Conversation", "Cinematic",
                               "GUI", "Movie", "Galaxy", "Minigame", "Photo", "FlyCam" };
    return (m >= 0 && m < 13) ? k[m] : "?";
}

// ---- Byte patterns (LExSDKv2 Init.hpp, LE1 block), scanned in the exe's executable sections only ----------------
static bool ParsePattern(const char* text, std::vector<int>& out) {
    out.clear();
    std::istringstream in(text);
    std::string tok;
    while (in >> tok) {
        if (tok == "??" || tok == "?") { out.push_back(-1); continue; }
        char* end = nullptr;
        const long v = std::strtol(tok.c_str(), &end, 16);
        if (!end || *end || v < 0 || v > 255) return false;
        out.push_back(static_cast<int>(v));
    }
    return !out.empty();
}

static std::vector<uintptr_t> ScanExe(const char* pattern, size_t limit = 4) {
    std::vector<uintptr_t> hits;
    std::vector<int> pat;
    if (!ParsePattern(pattern, pat)) return hits;
    const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    for (unsigned i = 0; i < nt->FileHeader.NumberOfSections && hits.size() < limit; ++i, ++sec) {
        if (!(sec->Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
        const uint8_t* p = reinterpret_cast<const uint8_t*>(base + sec->VirtualAddress);
        const size_t n = sec->Misc.VirtualSize;
        if (n < pat.size()) continue;
        for (size_t at = 0; at + pat.size() <= n && hits.size() < limit; ++at) {
            size_t k = 0;
            while (k < pat.size() && (pat[k] < 0 || p[at + k] == pat[k])) ++k;
            if (k == pat.size()) hits.push_back(reinterpret_cast<uintptr_t>(p + at));
        }
    }
    return hits;
}

static uintptr_t RipTarget(uintptr_t instr) {
    return instr + 7 + static_cast<intptr_t>(*reinterpret_cast<const int32_t*>(instr + 3));
}

void Stage1Probe::Globals() {
    EngineBridge& eb = EngineBridge::Get();
    const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    Log("Probe: globals: exe base " + Hex(base) + ", fixed RVAs: GObjects " + Hex(RVA_GObjects) + ", name pools " + Hex(RVA_GNames) +
        ", ProcessEvent vtable[" + std::to_string(VTable_ProcessEvent) + "]");
    struct P { const char* what; const char* pattern; uintptr_t fixedRva; };
    const P pats[] = {
        { "GObjects", "48 8B 05 ?? ?? ?? ?? 4D 8B 0C ?? 4D 85 C9", RVA_GObjects },
        { "name pools", "4C 8D 25 ?? ?? ?? ?? 33 F6 49 8B E9", RVA_GNames },
    };
    for (const P& p : pats) {
        const auto hits = ScanExe(p.pattern);
        if (hits.empty()) { Log(std::string("Probe: globals: ") + p.what + ": pattern NOT found"); continue; }
        const uintptr_t rva = RipTarget(hits[0]) - base;
        Log(std::string("Probe: globals: ") + p.what + ": pattern at " + Hex(hits[0] - base) + " -> " + Hex(rva) +
            (rva == p.fixedRva ? " (matches the fixed RVA)" : " (MISMATCH: fixed " + Hex(p.fixedRva) + ")") +
            (hits.size() > 1 ? " [" + std::to_string(hits.size()) + " matches]" : ""));
    }
    const auto ge = ScanExe("48 8B 05 ?? ?? ?? ?? 83 A0 ?? ?? ?? ?? DF E8");
    UObject* engine = ge.empty() ? nullptr : *reinterpret_cast<UObject**>(RipTarget(ge[0]));
    Log("Probe: globals: GEngine via pattern " + (engine ? eb.FullPath(engine) + " (" + eb.Name(eb.ClassOf(engine)) + ")" : std::string("none")) +
        " (in ME1 SFXEngine is a separate object, not GEngine)");
    TArray<UObject*>* objs = eb.GObjects();
    void* pe = nullptr;
    for (int i = 0; objs && i < objs->Count && i < 2000 && !pe; ++i)
        if (UObject* o = objs->Data[i]) pe = Field<void**>(o, 0)[VTable_ProcessEvent];
    const auto peh = ScanExe("57 48 81 EC 90 00 00 00 48 8D 6C 24 ?? 48 C7 45 ?? FE FF FF FF");
    Log("Probe: globals: ProcessEvent vtable slot -> " + Hex(reinterpret_cast<uintptr_t>(pe) - base) +
        (peh.empty() ? ", pattern NOT found" : ", pattern function start " + Hex(peh[0] - 5 - base) +
         (peh[0] - 5 == reinterpret_cast<uintptr_t>(pe) ? " (same)" : " (DIFFERENT)")) +
        "; GObjects count " + std::to_string(objs ? objs->Count : -1));
}

void Stage1Probe::NativeInfo(const std::string& spec) {
    const size_t dot = spec.find('.');
    if (dot == std::string::npos) { Log("Probe: nativeinfo <Owner.Function>"); return; }
    EngineBridge& eb = EngineBridge::Get();
    UFunction* f = eb.FindFunction(spec.substr(dot + 1).c_str(), spec.substr(0, dot).c_str());
    if (!f) { Log("Probe: nativeinfo " + spec + ": not found"); return; }
    char b[160];
    snprintf(b, sizeof(b), "FunctionFlags 0x%08X, iNative %d", Field<uint32_t>(f, Function_FunctionFlags), Field<int16_t>(f, Function_iNative));
    Log("Probe: nativeinfo " + spec + ": " + b + " (" + eb.FullPath(f) + ")");
}

APawn* Stage1Probe::FindPawn(const std::string& tag) {
    EngineBridge& eb = EngineBridge::Get();
    if (tag.empty() || Lower(tag) == "player") return eb.PlayerPawn();
    const std::string want = Lower(tag);
    if (want == "hostbody") return PortGame::HostBody();   // v0.20.45 (F3): the host's body on a client in ME1's hubs
    if (want == "standin" || want.compare(0, 8, "standin:") == 0) {   // v0.20.70 (ME1 QA): the nearest stand-in; v0.20.71: standin:<class>
        APawn* me = eb.PlayerPawn();
        return me ? PortCensus::Get().NearestStandIn(eb.Location(me), want.size() > 8 ? want.substr(8) : std::string()) : nullptr;
    }
    if (want == "shepard") {                      // v0.16.7: Shepard even while the PlayerController drives a squadmate
        for (APawn* p : eb.CollectPawns()) if (eb.IsA(p, "SFXPawn_Player")) return p;
        return nullptr;
    }
    // v0.21.187 (me1-qa 002249: `hp BioPawn_16` on the host read END80_07's BioPawn_16 or END80_08's, the krogan; names repeat across
    // levels): a name with a dot matches the end of the pawn's full path (BIOA_END80_08_DSG.TheWorld.PersistentLevel.BioPawn_16, or
    // just END80_08_DSG.TheWorld.PersistentLevel.BioPawn_16)
    if (want.find('.') != std::string::npos) {
        for (APawn* p : eb.CollectPawns()) {
            const std::string full = Lower(eb.FullPath(p));
            if (full.size() >= want.size() && full.compare(full.size() - want.size(), want.size(), want) == 0) return p;
        }
        return nullptr;
    }
    for (APawn* p : eb.CollectPawns())
        if (Lower(eb.FNameToString(eb.TagOf(p))) == want || Lower(eb.NameWithNumber(p)) == want) return p;
    // v0.20.38 (000669: `station kaidan` found nothing): a squad name as `claim` takes it (kaidan, garrus, ...): the shown one first
    if (const uint8_t id = PortGame::IdFromName(tag)) {
        APawn* any = nullptr;
        for (APawn* p : eb.CollectPawns()) {
            if (PortGame::Identify(p) != id || eb.IsA(p, "SFXPawn_Player")) continue;
            if (!(Field<uint32_t>(p, Actor_HiddenFlags) & Actor_bHidden)) return p;
            if (!any) any = p;
        }
        return any;
    }
    return nullptr;
}

// Squad: m_playerSquad's Members (stride checked: 0x74, 0x78 or the SDK's 0x73), then every hench_* pawn (ME1 reuses the
// tags on hub copies, so a tagged pawn is not necessarily in the squad: RESEARCH_LE1 B2).
void Stage1Probe::DumpSquad() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    UObject* squad = (wi && eb.IsA(wi, "BioWorldInfo")) ? Field<UObject*>(wi, BioWorldInfo_PlayerSquad) : nullptr;
    UClass* pawnClass = eb.FindClass("Pawn");
    Log("Probe: dumpsquad: m_playerSquad " + (squad ? eb.FullPath(squad) + " (" + eb.Name(eb.ClassOf(squad)) + ")" : std::string("none")));
    std::vector<UObject*> members;
    if (squad && eb.IsA(squad, "BioBaseSquad")) {
        auto& arr = Field<TArray<uint8_t>>(squad, BioBaseSquad_Members);
        if (arr.Data && arr.Count > 0 && arr.Count <= 16) {
            for (size_t stride : { size_t(0x74), size_t(0x78), MemberData_Size }) {
                bool allPawns = true;
                for (int i = 0; i < arr.Count && allPawns; ++i) {
                    UObject* m = *reinterpret_cast<UObject**>(arr.Data + i * stride + MemberData_SquadMember);
                    allPawns = m && IsValidReadPtr(m, 0x60) && eb.IsA(m, pawnClass);
                }
                Log("Probe: dumpsquad: " + std::to_string(arr.Count) + " members with stride " + Hex(stride) + ": " + (allPawns ? "all pawns" : "NOT all pawns"));
                if (!allPawns) continue;
                for (int i = 0; i < arr.Count; ++i) {
                    UObject* m = *reinterpret_cast<UObject**>(arr.Data + i * stride + MemberData_SquadMember);
                    members.push_back(m);
                    Log("Probe: dumpsquad:   member " + std::to_string(i) + ": " + eb.FullPath(m) + " class " + eb.Name(eb.ClassOf(m)) +
                        " tag " + eb.FNameToString(eb.TagOf(m)));
                }
                break;
            }
        } else {
            Log("Probe: dumpsquad: Members count " + std::to_string(arr.Count) + " (empty or unreadable)");
        }
    }
    for (APawn* p : eb.CollectPawns()) {
        const FNameRaw tag = eb.TagOf(p);
        const std::string t = Lower(eb.FNameToString(tag));
        if (t.rfind("hench_", 0) != 0) continue;
        AController* c = eb.ControllerOf(p);
        UObject* arch = Field<UObject*>(p, Object_ObjectArchetype);
        char raw[64];
        snprintf(raw, sizeof(raw), "(name index %u, number %d)", tag.Index, tag.Number);
        const bool inSquad = std::find(members.begin(), members.end(), p) != members.end();
        Log("Probe: dumpsquad: tagged " + eb.FullPath(p) + " class " + eb.Name(eb.ClassOf(p)) + " tag '" + eb.FNameToString(tag) + "' " + raw +
            " archetype " + (arch ? eb.FullPath(arch, 12) : std::string("None")) + " ctrl " + (c ? eb.Name(eb.ClassOf(c)) : "None") +
            (inSquad ? " [in the squad]" : " [NOT in the squad]"));
    }
}

void Stage1Probe::Streaming(const std::string& filter) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    if (!wi) { Log("Probe: streaming: no world"); return; }
    auto& levels = Field<TArray<UObject*>>(wi, WorldInfo_StreamingLevels);
    const std::string f = Lower(filter);
    int shown = 0, loaded = 0, visible = 0;
    for (int i = 0; levels.Data && i < levels.Count && i < 1024; ++i) {
        UObject* ls = levels.Data[i];
        if (!ls) continue;
        const uint32_t fl = Field<uint32_t>(ls, LevelStreaming_Flags);
        const bool isLoaded = Field<UObject*>(ls, LevelStreaming_LoadedLevel) != nullptr;
        if (isLoaded) ++loaded;
        if (fl & LevelStreaming_bIsVisible) ++visible;
        const std::string name = eb.FNameToString(Field<FNameRaw>(ls, LevelStreaming_PackageName));
        if (!f.empty() && Lower(name).find(f) == std::string::npos) continue;
        if (++shown > 200) continue;
        char b[48];
        snprintf(b, sizeof(b), "flags 0x%08X", fl);
        Log("Probe: streaming:   " + name + (isLoaded ? " loaded" : "") + ((fl & LevelStreaming_bIsVisible) ? " visible" : "") +
            ((fl & LevelStreaming_bShouldBeLoaded) ? " shouldLoad" : "") + ((fl & LevelStreaming_bShouldBeVisible) ? " shouldShow" : "") +
            ((fl & LevelStreaming_bHasLoadRequestPending) ? " pending" : "") + " (" + b + ")");
    }
    Log("Probe: streaming: " + std::to_string(levels.Count) + " levels on " + eb.MapName() + ", " + std::to_string(loaded) + " loaded, " +
        std::to_string(visible) + " visible");
}

// v0.21.148 (me1-qa's automation coverage, row I.2: the host's helmet toggle was never tested): `helmet [on|off|toggle] [tag]`
// (default: toggle on our pawn) does what the squad screen's helmet button does, BioSFHandler_CharacterRecord.ToggleHelmet
// (SFXGame.txt #20343): BioPawn.SetHeadGearVisiblePreference(!GetHeadGearVisiblePreference()) (native, #26576). The screen's other
// call (m_UIWorld.UpdateHeadGearVisibility) only updates its preview pawn. The host's ShepardLook then sends it to the clients.
void Stage1Probe::Helmet(const std::string& arg) {
    EngineBridge& eb = EngineBridge::Get();
    std::istringstream in(arg);
    std::string how, tag;
    in >> how >> tag;
    how = Lower(how);
    if (how != "on" && how != "off" && how != "toggle") { tag = how; how = "toggle"; }
    APawn* p = FindPawn(tag);
    if (!p || !eb.IsA(p, "BioPawn")) { Log("Probe: helmet: no BioPawn '" + tag + "'"); return; }
    Parms::BoolReturn r{ 0 };
    const bool got = eb.Call(p, "GetHeadGearVisiblePreference", "BioPawn", &r);
    const bool before = r.ReturnValue != 0;
    const bool want = how == "on" ? true : how == "off" ? false : !before;
    Parms::BoolParm h{ want ? 1u : 0u };
    const bool set = eb.Call(p, "SetHeadGearVisiblePreference", "BioPawn", &h);
    Parms::BoolReturn r2{ 0 };
    const bool got2 = eb.Call(p, "GetHeadGearVisiblePreference", "BioPawn", &r2);
    Log("Probe: helmet " + eb.NameWithNumber(p) + ": " + (got ? (before ? "shown" : "hidden") : std::string("?")) + " -> asked " +
        (want ? "shown" : "hidden") + (set ? "" : " (call FAILED)") + ", now " + (got2 ? (r2.ReturnValue ? "shown" : "hidden") : std::string("?")));
}

// ME1 health lives on the pawn's behavior (BioEpicPawnBehavior), not in a module.
void Stage1Probe::Health(const std::string& tag) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* p = FindPawn(tag);
    UObject* beh = (p && eb.IsA(p, "BioPawn")) ? Field<UObject*>(p, BioPawn_Behavior) : nullptr;
    if (!p) { Log("Probe: hp " + tag + ": no such pawn"); return; }
    if (!beh) {   // v0.21.10 (ME1 QA 001389: the Mako section's turret BioPawn_0 has no behavior): the pawn's own Health
        char b[200];
        snprintf(b, sizeof(b), "Pawn.Health %d / HealthMax %d; EngineBridge health %.1f / %.1f, shields %.1f",
                 Field<int32_t>(p, Pawn_HealthInt), Field<int32_t>(p, Pawn_HealthMaxInt), eb.GetHealth(p), eb.GetMaxHealth(p), eb.GetShields(p));
        Log("Probe: hp " + eb.FullPath(p) + " (" + eb.Name(eb.ClassOf(p)) + ", no behavior): " + b);   // v0.21.187: the full path
        return;
    }
    Parms::FloatReturn h{ -1 }, mh{ -1 };
    const bool c1 = eb.Call(beh, "GetCurrentHealth", "BioEpicPawnBehavior", &h);
    const bool c2 = eb.Call(beh, "GetMaxHealth", "BioEpicPawnBehavior", &mh);
    char b[200];   // v0.21.17 (me1-qa 001422: the shield side of a damage report couldn't be checked): shields too
    snprintf(b, sizeof(b), "health %.1f / max %.1f, shields %.1f (calls %d %d)", h.ReturnValue, mh.ReturnValue, eb.GetShields(p), c1 ? 1 : 0, c2 ? 1 : 0);
    Log("Probe: hp " + eb.FullPath(p) + ": behavior " + eb.Name(eb.ClassOf(beh)) + ", " + b);   // v0.21.187: the full path
    // v0.21.192 (me1-qa 002280): on a client, what the host last sent for it and what we applied
    if (NetManager::Get().IsClient()) Log("Probe: hp " + eb.NameWithNumber(p) + " net: " + PortCombat::Get().NetHealthLine(p));
}

// sethp|setsh <tag|player> <percent> (v0.21.200, me1-qa E2377-1): a share of that pawn's own maximum, in this game only, never below 1
// health (a host's Shepard at 1% or less counts as down: PortRevive). Its regen may raise it again.
void Stage1Probe::SetPool(const std::string& args, bool shields) {
    EngineBridge& eb = EngineBridge::Get();
    std::istringstream in(args);
    std::string tag;
    float pct = -1;
    in >> tag >> pct;
    const char* what = shields ? "setsh" : "sethp";
    APawn* p = tag.empty() ? nullptr : FindPawn(tag);
    if (!p || !(pct >= 0 && pct <= 100) || !eb.IsA(p, "BioPawn")) { Log(std::string("Probe: ") + what + " <tag|player> <percent 0-100>: no such BioPawn, or no percent"); return; }
    const float before = shields ? eb.GetShields(p) : eb.GetHealth(p), top = shields ? eb.GetMaxShields(p) : eb.GetMaxHealth(p);
    if (before < 0 || top <= 0) { Log(std::string("Probe: ") + what + " " + eb.NameWithNumber(p) + ": nothing to set"); return; }
    const float want = shields ? top * pct / 100.0f : std::max(1.0f, top * pct / 100.0f);
    const bool ok = shields ? eb.SetShields(p, want) : eb.SetHealth(p, want);
    char b[120];
    snprintf(b, sizeof(b), ": %.1f -> %.1f of %.1f%s", before, want, top, ok ? "" : " (call FAILED)");
    Log(std::string("Probe: ") + what + " " + eb.NameWithNumber(p) + b);
    Health(tag);
}

void Stage1Probe::Teleport(float dist) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = eb.PlayerPawn();
    if (!me) { Log("Probe: tp: no player pawn"); return; }
    const FVector from = eb.Location(me);
    const double yaw = eb.Rotation(me).Yaw * 3.14159265358979 / 32768.0;
    Parms::SetLocation p{};
    p.NewLocation = { from.X + static_cast<float>(std::cos(yaw) * dist), from.Y + static_cast<float>(std::sin(yaw) * dist), from.Z };
    const bool called = eb.Call(me, "SetLocation", "Actor", &p);
    const FVector to = eb.Location(me);
    char b[200];
    snprintf(b, sizeof(b), "Probe: tp %.0f: called %d, returned %u, moved %.0f units (%.0f,%.0f,%.0f -> %.0f,%.0f,%.0f)", dist, called ? 1 : 0,
             p.ReturnValue, (to - from).Size(), from.X, from.Y, from.Z, to.X, to.Y, to.Z);
    Log(b);
}

void Stage1Probe::ConvInfo() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    UObject* conv = (wi && eb.IsA(wi, "BioWorldInfo")) ? Field<UObject*>(wi, BioWorldInfo_CurrentConversation) : nullptr;
    if (!conv) { Log("Probe: convinfo: no current conversation (m_oCurrentConversation None)"); return; }
    auto& idx = Field<TArray<int32_t>>(conv, Conversation_ReplyIndices);
    std::string replies;
    for (int i = 0; idx.Data && i < idx.Count && i < 12; ++i) replies += (i ? "," : "") + std::to_string(idx.Data[i]);
    Log("Probe: convinfo " + eb.FullPath(conv) + ": resref " + std::to_string(Field<int32_t>(conv, Conversation_ResRefID)) + ", entry " +
        std::to_string(Field<int32_t>(conv, Conversation_CurrentEntry)) + ", selected " + std::to_string(Field<int32_t>(conv, Conversation_SelectedReply)) +
        ", delayed reply " + std::to_string(Field<int32_t>(conv, Conversation_DelayedReplyChoice)) + ", dialog mode " +
        std::to_string(Field<int32_t>(conv, Conversation_DialogMode)) + ", ended " +
        std::to_string((Field<uint32_t>(conv, Conversation_Flags2C0) & Conversation_bConversationEnded) ? 1 : 0) +
        "; reply indices [" + replies + "]; game mode " + std::to_string(eb.CurrentGameMode()));
}

// v0.19.11 (overnight Track 4.2, as ME2's v0.19.8 E3.5): reply <n> [queue|select] calls BioConversation.QueueReply /
// SelectReply(n) on m_oCurrentConversation, so a recipe answers the wheel without clicking it by screen position. n is the
// wheel position (0 = the first entry of m_lstCurrentReplyIndices), the argument PortTalk's ChooseReply gives QueueReply;
// the reply index at that position is logged. convinfo now and 1.5 s later.
void Stage1Probe::Reply(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    std::istringstream in(args);
    int n = -1;
    std::string how = "queue";
    in >> n >> how;
    UObject* wi = eb.WorldInfo();
    UObject* conv = (wi && eb.IsA(wi, "BioWorldInfo")) ? Field<UObject*>(wi, BioWorldInfo_CurrentConversation) : nullptr;
    if (!conv || n < 0) {
        Log("Probe: reply <wheel position 0..5> [queue|select] (not convinfo's reply index): " +
            std::string(conv ? "no reply number" : "no current conversation"));
        return;
    }
    const bool select = Lower(how) == "select";
    auto& idx = Field<TArray<int32_t>>(conv, Conversation_ReplyIndices);
    Log("Probe: reply: wheel position " + std::to_string(n) + " of " + std::to_string(idx.Data ? idx.Count : 0) +
        (idx.Data && n < idx.Count ? " = reply index " + std::to_string(idx.Data[n]) : std::string(" (no entry there)")) +
        "; selected " + std::to_string(Field<int32_t>(conv, Conversation_SelectedReply)));
    // v0.20.137 (ME1 QA 001274: `reply 0` on an entry whose only reply index is -1 crashed the game in QueueReply): only a
    // position that holds a reply
    if (!idx.Data || n >= idx.Count || idx.Data[n] < 0) { Log("Probe: reply " + std::to_string(n) + ": no reply at that position; not sent"); ConvInfo(); return; }
    Parms::ConvReply r{ n, 0 };
    const bool called = eb.Call(conv, select ? "SelectReply" : "QueueReply", "BioConversation", &r);
    Log("Probe: reply " + std::to_string(n) + ": " + (select ? "SelectReply" : "QueueReply") + " called " + std::to_string(called) +
        ", returned " + std::to_string(r.ReturnValue) + " (convinfo now and 1.5 s later)");
    ConvInfo();
    m_replyCheckAtMs = EngineBridge::NowMs() + 1500.0;
}

void Stage1Probe::SaveInfo() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    UObject* save = (wi && eb.IsA(wi, "BioWorldInfo")) ? Field<UObject*>(wi, BioWorldInfo_CurrentGame) : nullptr;
    UClass* sfxEngine = eb.FindClass("SFXEngine");
    UObject* engine = nullptr;
    TArray<UObject*>* objs = eb.GObjects();
    for (int32_t i = 0; sfxEngine && objs && i < objs->Count && !engine; ++i) {
        UObject* o = objs->Data[i];
        if (o && eb.ClassOf(o) == sfxEngine && strncmp(eb.Name(o), "Default__", 9) != 0) engine = o;
    }
    Log("Probe: saveinfo: BioWorldInfo.CurrentGame " + (save ? eb.FullPath(save) + " (" + eb.Name(eb.ClassOf(save)) + ")" : std::string("none")) +
        ", SFXEngine " + (engine ? eb.FullPath(engine) : std::string("none")) + ", map " + eb.MapName());
}

int LE1SaveRecords(const std::string& career, const std::string& stem, bool* found, std::string* names);   // EngineBridgeGame.cpp

// v0.20.19: saverecords [career]: what the game's Load Game list holds for a career (all careers without one).
void Stage1Probe::SaveRecords(const std::string& career) {
    std::string names;
    const int n = LE1SaveRecords(career, "", nullptr, &names);
    Log("Probe: saverecords " + (career.empty() ? std::string("(all)") : career) + ": " +
        (n < 0 ? std::string("no BioSaveGame or the call failed")
               : std::to_string(n) + " record(s)" + (n ? ": " + names + (n > 12 ? ", ..." : "") : std::string())));
}

// v0.21.182 (me1-qa's coverage row A.1, n19: the client follows a new MANUAL save): `savenew` writes the career's next numbered save,
// <Career>_NN, the name a Save menu "new save" takes, through the exe's own SAVEGAME console command (as QuickSave's QUICKSAVEGAME;
// BioBasePlayerController.QuickSave, SFXGame.txt #10008), after the same IsAbleToSave check. Whether SAVEGAME takes that form is what
// the probe's first run shows: the line names the file to look for.
static void SaveNewLE1() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    UObject* save = (wi && eb.IsA(wi, "BioWorldInfo")) ? Field<UObject*>(wi, BioWorldInfo_CurrentGame) : nullptr;
    const std::string career = save && eb.IsLiveObject(save) ? EngineBridge::FStringToUtf8(Field<FStringRaw>(save, BioSaveGame_CharacterID)) : std::string();
    if (career.empty() || career.find_first_of(" \"\\/") != std::string::npos) { Log("Probe: savenew: no career (BioWorldInfo.CurrentGame's character id '" + career + "')"); return; }
    std::string reason;
    if (!eb.CanSave(&reason)) { Log("Probe: savenew: the game can't save here (" + reason + ")"); return; }
    int top = 0;
    const std::wstring dir = SaveGameDirectoryW() + L"\\" + std::wstring(career.begin(), career.end());
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((dir + L"\\*.pcsav").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        const std::wstring pre = std::wstring(career.begin(), career.end()) + L"_";
        do {
            const std::wstring n = fd.cFileName;
            if (n.size() > pre.size() + 6 && _wcsnicmp(n.c_str(), pre.c_str(), pre.size()) == 0) {
                const std::wstring num = n.substr(pre.size(), n.size() - pre.size() - 6);
                if (!num.empty() && num.find_first_not_of(L"0123456789") == std::wstring::npos) top = std::max(top, _wtoi(num.c_str()));
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    char stem[96];
    snprintf(stem, sizeof stem, "%s_%02d", career.c_str(), top + 1);
    const std::string cmd = std::string("nextframedefer savegame ") + stem + " DevId=-1";
    const bool ok = eb.ExecuteConsoleCommand(std::wstring(cmd.begin(), cmd.end()));
    Log(std::string("Probe: savenew: '") + cmd + "' " + (ok ? "sent" : "FAILED") + "; look for " + career + "\\" + stem + ".pcsav (highest number before: " + std::to_string(top) + ")");
}

// BioSaveGame.LoadMostRecentSaveRecord(character): ME1's own "continue" for one career folder (e.g. John04).
void Stage1Probe::LoadRecent(const std::string& career) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    UObject* save = (wi && eb.IsA(wi, "BioWorldInfo")) ? Field<UObject*>(wi, BioWorldInfo_CurrentGame) : nullptr;
    if (!save) { Log("Probe: loadrecent: no BioWorldInfo.CurrentGame"); return; }
    std::vector<wchar_t> buf(career.begin(), career.end());
    buf.push_back(L'\0');
    Parms::LoadMostRecentSaveRecord p{};
    p.sCharacterID = { buf.data(), static_cast<int32_t>(buf.size()), static_cast<int32_t>(buf.size()) };
    eb.SetInputLocked(false);
    const bool called = eb.Call(save, "LoadMostRecentSaveRecord", "BioSaveGame", &p);
    Log("Probe: loadrecent " + career + ": called " + std::to_string(called) + ", LoadGameResult " + std::to_string(p.ReturnValue));
    m_loadCheckAtMs = EngineBridge::NowMs() + 20000.0;
    m_loadCheckEpoch = eb.WorldEpoch();
    m_loadCheckWhat = career;
}


// ---- v0.16.5: ME1 Stage 1 run 2 probes ----------------------------------------------------------------------------
static UObject* BehaviorOf(APawn* p) {
    EngineBridge& eb = EngineBridge::Get();
    return (p && eb.IsA(p, "BioPawn")) ? Field<UObject*>(p, BioPawn_Behavior) : nullptr;
}

// v0.16.8 helpers (goto, fight, cast)
static bool MoveTo(APawn* p, const FVector& at) {
    Parms::SetLocation s{};
    s.NewLocation = { at.X, at.Y, at.Z };
    return EngineBridge::Get().Call(p, "SetLocation", "Actor", &s) && s.ReturnValue != 0;
}

static bool PawnIsDead(APawn* p) {
    Parms::BoolReturn d{ 0 };
    EngineBridge::Get().Call(p, "IsDead", "Pawn", &d);
    return d.ReturnValue != 0;
}

static std::string StateOf(UObject* o) {
    if (!o) return "-";
    Parms::NameReturn n{};
    EngineBridge::Get().Call(o, "GetStateName", "Object", &n);
    return EngineBridge::Get().FNameToString(n.ReturnValue);
}

static float BehaviorHealth(APawn* p) {
    UObject* beh = BehaviorOf(p);
    Parms::FloatReturn h{ -1 };
    if (beh) EngineBridge::Get().Call(beh, "GetCurrentHealth", "BioEpicPawnBehavior", &h);
    return h.ReturnValue;
}

static uint32_t InCombat(AController* c) {
    Parms::IsInCombat ic{ 0, 0 };
    if (c) EngineBridge::Get().Call(c, "IsInCombat", "Controller", &ic);
    return ic.ReturnValue;
}

// AbilityEnable(bEnable, DT_AI, 'All') on the pawn's behavior: what the game's own DisableAi cheat and death use.
void Stage1Probe::SetAI(const std::string& tag, bool enable) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* p = FindPawn(tag);
    UObject* beh = BehaviorOf(p);
    if (!beh) { Log("Probe: ai " + tag + ": no BioPawn with a behavior"); return; }
    FNameRaw all{};
    if (!eb.FindName("All", all)) { Log("Probe: ai: the name 'All' was not found in the name pools"); return; }
    Parms::AbilityEnable a{};
    a.bEnable = enable ? 1u : 0u;
    a.eEnableType = DisableType_AI;
    a.nmSubType = all;
    a.ReturnValue = -99;
    const bool called = eb.Call(beh, "AbilityEnable", "BioActorBehavior", &a);
    AController* c = eb.ControllerOf(p);
    Parms::NameReturn st{};
    if (c) eb.Call(c, "GetStateName", "Object", &st);
    Log("Probe: ai " + std::string(enable ? "on " : "off ") + eb.NameWithNumber(p) + ": AbilityEnable(" + (enable ? "TRUE" : "FALSE") +
        ", DT_AI, 'All' = name index " + std::to_string(all.Index) + ") called " + std::to_string(called) + ", returned " +
        std::to_string(a.ReturnValue) + "; controller " + (c ? eb.Name(eb.ClassOf(c)) : "None") + " state " + eb.FNameToString(st.ReturnValue));
}

static UObject* PowerByName(UObject* beh, const std::string& name, std::string* list) {
    EngineBridge& eb = EngineBridge::Get();
    if (!beh || !eb.IsA(beh, "BioEpicPawnBehavior")) return nullptr;
    auto& powers = Field<TArray<UObject*>>(beh, EpicBehavior_Powers);
    UObject* found = nullptr;
    UObject* anyDelivery = nullptr;
    for (int i = 0; powers.Data && i < powers.Count && i < 48; ++i) {
        UObject* pw = powers.Data[i];
        if (!pw) continue;
        const std::string n = eb.FNameToString(Field<FNameRaw>(pw, Power_nmPower));
        if (list) {
            char b[96];
            snprintf(b, sizeof(b), " cooldown %.1f/%.1f enabled %d", Field<float>(pw, Power_CooldownRemaining), Field<float>(pw, Power_TotalCooldownTime),
                     Field<int32_t>(pw, Power_Enabled));
            *list += (list->empty() ? "" : ", ") + n + " (" + eb.Name(eb.ClassOf(pw)) + b + ")";
        }
        // v0.16.8: "any" = an enabled power that is ready (m_fTotalCooldownTime reads 0 for every power, so v0.16.5's
        // rule never matched: "has no power 'any'"); an offensive *_Delivery power first, then any other.
        if (Lower(name) == "any") {
            const bool ready = Field<int32_t>(pw, Power_Enabled) != 0 && Field<float>(pw, Power_CooldownRemaining) <= 0.0f &&
                               Lower(n).find("passive") == std::string::npos;
            if (ready && !found) found = pw;
            if (ready && !anyDelivery && Lower(n).find("_delivery") != std::string::npos) anyDelivery = pw;
            continue;
        }
        if (!found && !name.empty() && Lower(n) == Lower(name)) found = pw;
    }
    return anyDelivery ? anyDelivery : found;
}

void Stage1Probe::Powers(const std::string& tag) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* p = FindPawn(tag);
    std::string list;
    PowerByName(BehaviorOf(p), "", &list);
    Log("Probe: powers " + (p ? eb.NameWithNumber(p) : tag) + ": " + (list.empty() ? std::string("none (no BioEpicPawnBehavior?)") : list));
}

// cast <tag> <power|any> [target tag|nearest|none] [order|ai]:
//   order (default): BioPlayerController.SquadOrderUsePower(Name, Pawn) + ApplyTacticalOrders(), what the game's own
//   UsePower cheat does for a squad pawn (v0.16.5 skipped ApplyTacticalOrders: Garrus's and Tali's casts at a krogan never
//   fired, Cowork 2026-10-17). ME1's order has no target parameter: the caster's behavior m_oCurrentTarget is set first.
//   ai: BioAiController.AddUsePower(Name, target, TRUE, -1) (the cheat's path for pawns outside the player's squad).
// Logs what could stop it: distance, hostility, line of sight is not checked; both sides' combat state and controllers.
void Stage1Probe::Cast(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    std::istringstream in(args);
    std::string tag, power, target, method;
    in >> tag >> power >> target >> method;
    APawn* p = FindPawn(tag);
    UObject* beh = BehaviorOf(p);
    UObject* pw = PowerByName(beh, power, nullptr);
    if (!pw) { Log("Probe: cast: " + tag + " has no power '" + power + "'" + (Lower(power) == "any" ? " ready (all on cooldown or disabled?)" : "") + " (see powers)"); return; }
    APawn* t = nullptr;
    if (Lower(target) == "nearest") {
        const std::vector<APawn*> squad = SquadMembers();
        float best = 1e12f;
        for (APawn* e : eb.CollectPawns()) {
            if (e == p || e == eb.PlayerPawn() || !eb.IsA(e, "BioPawn") || PawnIsDead(e)) continue;
            if (std::find(squad.begin(), squad.end(), e) != squad.end()) continue;
            Parms::IsHostile h{ e, 0 };
            eb.Call(p, "IsHostile", "Pawn", &h);
            if (!h.ReturnValue) continue;                       // v0.16.8: hostiles only (turrets and civilians were picked)
            const float d = (eb.Location(e) - eb.Location(p)).SizeSquared();
            if (d < best) { best = d; t = e; }
        }
    } else if (!target.empty() && Lower(target) != "none") {
        t = FindPawn(target);
        // v0.20.13 (000510 E32-4: `BioPawn_20` didn't resolve): a pawn not in the PawnList (a hidden room's) by its name
        if (!t) {
            UClass* bp = eb.FindClass("BioPawn");
            TArray<UObject*>* objs = eb.GObjects();
            const std::string want = Lower(target);
            for (int32_t i = 0; bp && objs && objs->Data && i < objs->Count && !t; ++i) {
                UObject* o = objs->Data[i];
                if (o && eb.IsA(o, bp) && !eb.IsPendingKill(o) && Lower(eb.NameWithNumber(o)) == want)
                    t = reinterpret_cast<APawn*>(o);
            }
            Log("Probe: cast: target '" + target + "' " + (t ? "not in the pawn list; found in GObjects" : "not found (pawn list or GObjects)"));
        }
    }
    // v0.20.13 (000510 E32-1: the probe aimed Shepard's Barrier at the geth drone): a buff is aimed at its caster
    const bool selfBuff = PortGame::IsSelfBuffLE1(eb.FNameToString(Field<FNameRaw>(pw, Power_nmPower)));
    if (selfBuff) t = p;
    UObject* before = Field<UObject*>(beh, Behavior_CurrentTarget);
    if (t) Field<UObject*>(beh, Behavior_CurrentTarget) = t;
    const FNameRaw nm = Field<FNameRaw>(pw, Power_nmPower);
    const float cd0 = Field<float>(pw, Power_CooldownRemaining);
    AController* c = eb.ControllerOf(p);
    std::string result;
    if (Lower(method) == "ai") {
        Parms::AddUsePower a{};
        a.nmPower = nm;
        a.oTarget = t;
        a.bOrderedByPlayer = 1;
        a.fTimeOut = -1.0f;
        if (t) { const FVector tl = eb.Location(t); a.vTarget = { tl.X, tl.Y, tl.Z }; }
        const bool called = c && eb.IsA(c, "BioAiController") && eb.Call(c, "AddUsePower", "BioAiController", &a);
        result = "AddUsePower called " + std::to_string(called) + ", returned " + (a.ReturnValue ? eb.Name(eb.ClassOf(static_cast<UObject*>(a.ReturnValue))) : std::string("None"));
    } else {
        if (!selfBuff) PortGame::NoteOrderTargetLE1(p, t);   // v0.20.20: the host's cast reader falls back to it
        Parms::SquadOrderUsePower o{ nm, p };
        Parms::NoParms none{};
        const bool called = eb.PC() && eb.Call(eb.PC(), "SquadOrderUsePower", "BioPlayerController", &o);
        const bool applied = called && eb.Call(eb.PC(), "ApplyTacticalOrders", "BioPlayerController", &none);
        result = "SquadOrderUsePower called " + std::to_string(called) + ", ApplyTacticalOrders " + std::to_string(applied);
    }
    std::string why;
    if (selfBuff) why = "; a buff: aimed at its caster";
    else if (t) {
        Parms::IsHostile h{ t, 0 };
        eb.Call(p, "IsHostile", "Pawn", &h);
        char b[160];
        snprintf(b, sizeof(b), "; target %.0f units away, hostile %u, target in combat %u, target health %.0f",
                 (eb.Location(t) - eb.Location(p)).Size(), h.ReturnValue, InCombat(eb.ControllerOf(t)), BehaviorHealth(t));
        why = b;
    }
    UObject* cmd = eb.PC() ? Field<UObject*>(eb.PC(), BioPC_CommandTarget) : nullptr;
    Log("Probe: cast " + eb.NameWithNumber(p) + " " + eb.FNameToString(nm) + " at " + (t ? eb.NameWithNumber(t) : std::string("(current target ") +
        (before ? eb.NameWithNumber(before) : std::string("none")) + ")") + ": " + result + ", cooldown before " + std::to_string(cd0) +
        "; caster ctrl " + (c ? std::string(eb.Name(eb.ClassOf(c))) + " state " + StateOf(c) : std::string("None")) + ", caster in combat " +
        std::to_string(InCombat(c)) + ", PC command target " + (cmd ? eb.NameWithNumber(cmd) : std::string("none")) + why);
    m_castCheckAtMs = EngineBridge::NowMs() + 1500.0;
    m_castPower = pw;
    m_castPawn = p;
}

void Stage1Probe::Plot(int id) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    UObject* table = (wi && eb.IsA(wi, "BioWorldInfo")) ? Field<UObject*>(wi, BioWorldInfo_GlobalVariables) : nullptr;
    if (!table) { Log("Probe: plot: no global variable table"); return; }
    Parms::PlotGetBool g{ id, 0 };
    const bool called = eb.Call(table, "GetBool", "BioGlobalVariableTable", &g);
    auto& bits = Field<TArray<int32_t>>(table, GlobalVars_BoolVariables);
    int raw = -1;
    if (bits.Data && id >= 0 && id / 32 < bits.Count) raw = (bits.Data[id / 32] >> (id % 32)) & 1;
    Log("Probe: plot bool " + std::to_string(id) + ": GetBool " + (called ? std::to_string(g.ReturnValue) : std::string("not called")) +
        ", raw bit " + std::to_string(raw) + " (BoolVariables " + std::to_string(bits.Count) + " words, table " + eb.FullPath(table) + ")");
}

void Stage1Probe::PlotScan() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    UObject* table = (wi && eb.IsA(wi, "BioWorldInfo")) ? Field<UObject*>(wi, BioWorldInfo_GlobalVariables) : nullptr;
    auto* bits = table ? &Field<TArray<int32_t>>(table, GlobalVars_BoolVariables) : nullptr;
    int found = 0;
    for (int w = 0; bits && bits->Data && w < bits->Count && found < 8; ++w)
        for (int b = 0; b < 32 && found < 8; ++b)
            if ((bits->Data[w] >> b) & 1) { Plot(w * 32 + b); ++found; }
    if (!found) Log("Probe: plot scan: no set bit found");
}

void Stage1Probe::Keybinds(const std::string& filter) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    UObject* mgr = (pc && eb.IsA(pc, "BioPlayerController")) ? Field<UObject*>(pc, BioPC_GameModeManager) : nullptr;
    if (!mgr) { Log("Probe: keybinds: no game mode manager"); return; }
    auto& modes = Field<TArray<UObject*>>(mgr, GameModeManager_GameModes);
    // v0.20.48 (ME1 QA's 000722): `keybinds =<key>` matches that key name exactly, in every mode (a plain filter: substring, mode 0)
    const bool exact = !filter.empty() && filter[0] == '=';
    const std::string f = Lower(exact ? filter.substr(1) : filter);
    for (int m = 0; modes.Data && m < modes.Count && m < 16; ++m) {
        UObject* mode = modes.Data[m];
        if (!mode) continue;
        auto& binds = Field<TArray<uint8_t>>(mode, GameModeBase_Bindings);
        if (!binds.Data || binds.Count <= 0 || binds.Count > 2000) { Log("Probe: keybinds: mode " + std::to_string(m) + " (" + eb.Name(eb.ClassOf(mode)) + "): no bindings"); continue; }
        size_t stride = 0;
        for (size_t st : { KeyBind_PackedStride, size_t(0x20) }) {
            bool ok = true;
            for (int i = 0; i < binds.Count && i < 8 && ok; ++i) {
                const FNameRaw n = *reinterpret_cast<const FNameRaw*>(binds.Data + i * st + KeyBind_Name);
                const FStringRaw c = *reinterpret_cast<const FStringRaw*>(binds.Data + i * st);
                ok = (n.Index >> 29) < 8 && n.Number >= 0 && n.Number < 1000 && c.Count >= 0 && c.Count < 1024 && (c.Count == 0 || IsValidReadPtr(c.Data, 2));
            }
            if (ok) { stride = st; break; }
        }
        if (!stride) { Log("Probe: keybinds: mode " + std::to_string(m) + ": bindings unreadable"); continue; }
        int shown = 0;
        // v0.21.148 (me1-qa 001882: mode 1's XboxTypeS_B never listed): a non-empty filter searches every mode; a binding the Mako
        // block holds back (FName None, number 0x7C0E: MakoGunnerLE1's kPadBlockedNumber) shows as 'held back' (filter 'held')
        const bool all = exact || !f.empty();
        if (m == 0 || all) {
            for (int i = 0; i < binds.Count; ++i) {
                const uint8_t* e = binds.Data + i * stride;
                const FNameRaw rawName = *reinterpret_cast<const FNameRaw*>(e + KeyBind_Name);
                const bool held = rawName.Index == 0 && rawName.Number == 0x7C0E;
                const std::string name = held ? std::string("(held back by the mod)") : eb.FNameToString(rawName);
                const std::string cmd = EngineBridge::FStringToUtf8(*reinterpret_cast<const FStringRaw*>(e));
                if (exact ? Lower(name) != f : (!f.empty() && Lower(name).find(f) == std::string::npos && Lower(cmd).find(f) == std::string::npos)) continue;
                if (++shown > 40) continue;
                Log("Probe: keybinds: mode " + std::to_string(m) + " " + name + " -> " + cmd);
            }
        }
        Log("Probe: keybinds: mode " + std::to_string(m) + " (" + eb.Name(eb.ClassOf(mode)) + "): " + std::to_string(binds.Count) +
            " bindings, stride " + Hex(stride) + (m == 0 || all ? ", " + std::to_string(shown) + " matching" : std::string()));
    }
}


// ---- v0.16.6: ways to freeze a squadmate's AI (RESEARCH_LE1 B4) ------------------------------------------------------
void Stage1Probe::AIInfo(const std::string& tag) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* p = FindPawn(tag);
    AController* c = p ? eb.ControllerOf(p) : nullptr;
    if (!c) { Log("Probe: aiinfo " + tag + ": no pawn / controller"); return; }
    Parms::NameReturn st{};
    eb.Call(c, "GetStateName", "Object", &st);
    Parms::BoolReturn paused{ 0 };
    const bool isBio = eb.IsA(c, "BioAiController");
    if (isBio) eb.Call(c, "IsControllerPaused", "BioAiController", &paused);
    char b[96];
    snprintf(b, sizeof(b), " velocity %.0f", eb.Velocity(p).Size());
    Log("Probe: aiinfo " + eb.NameWithNumber(p) + ": controller " + eb.NameWithNumber(c) + " (" + eb.Name(eb.ClassOf(c)) + "), state " +
        eb.FNameToString(st.ReturnValue) + (isBio ? std::string(", paused ") + (paused.ReturnValue ? "yes" : "no") : std::string()) + b);
}

void Stage1Probe::AIControl(const std::string& tag, const std::string& how) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* p = FindPawn(tag);
    AController* c = p ? eb.ControllerOf(p) : nullptr;
    if (!c || !eb.IsA(c, "BioAiController")) { Log("Probe: " + how + " " + tag + ": no BioAiController"); return; }
    const std::string before = eb.NameWithNumber(c) + " (" + eb.Name(eb.ClassOf(c)) + ")";
    bool called = false;
    if (how == "aipause") { Parms::NoParms n{}; called = eb.Call(c, "PauseController", "BioAiController", &n); }
    else if (how == "aiunpause") { Parms::NoParms n{}; called = eb.Call(c, "UnPauseController", "BioAiController", &n); }
    else if (how == "aiswap") {
        UClass* inactive = eb.FindClass("BioAI_Inactive");
        if (!inactive) { Log("Probe: aiswap: class BioAI_Inactive not found"); return; }
        Parms::ChangeAI ch{ inactive, 1 };
        called = eb.Call(c, "ChangeAI", "BioAiController", &ch);
    }
    else if (how == "airestore") { Parms::NoParms n{}; called = eb.Call(c, "RestoreAI", "BioAiController", &n); }
    AController* after = eb.ControllerOf(p);
    Log("Probe: " + how + " " + eb.NameWithNumber(p) + ": called " + std::to_string(called) + ", controller " + before + " -> " +
        (after ? eb.NameWithNumber(after) + " (" + eb.Name(eb.ClassOf(after)) + ")" : std::string("None")));
    AIInfo(tag);
}

// watchpawn <tag> [s]: how far the pawn moves in a while (and how far it ends up from Shepard).
void Stage1Probe::WatchPawn(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    std::istringstream in(args);
    std::string tag;
    double s = 4;
    in >> tag >> s;
    APawn* p = FindPawn(tag);
    if (!p) { Log("Probe: watchpawn " + tag + ": no such pawn"); return; }
    m_watchPawn = p;
    m_watchFrom = eb.Location(p);
    m_watchShepFrom = eb.PlayerPawn() ? eb.Location(eb.PlayerPawn()) : FVector();
    m_watchUntilMs = EngineBridge::NowMs() + std::max(1.0, s) * 1000.0;
    m_watchEpoch = eb.WorldEpoch();
}


// ---- v0.16.7: client-style possession (RESEARCH_LE1 B5) -------------------------------------------------------------
static UObject* SquadOf(APawn* p) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    return (wi && eb.IsA(wi, "BioWorldInfo")) ? Field<UObject*>(wi, BioWorldInfo_PlayerSquad) : nullptr;
}

// possess <tag>: PlayerController.Possess(squadmate), the ME3 client's way. Remembers the pawn's AI controller.
void Stage1Probe::Possess(const std::string& tag) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* p = FindPawn(tag);
    APawn* shep = FindPawn("shepard");
    if (!p || p == shep) { Log("Probe: possess " + tag + ": no such squadmate"); return; }
    m_possessed = p;
    m_possessedAI = eb.ControllerOf(p);
    const bool ok = eb.PossessWithPlayerController(p);
    Log("Probe: possess " + eb.NameWithNumber(p) + ": " + (ok ? "OK" : "FAILED") + "; its AI controller was " +
        (m_possessedAI ? eb.NameWithNumber(m_possessedAI) : std::string("None")) + "; Shepard's controller now " +
        (shep && eb.ControllerOf(shep) ? eb.NameWithNumber(eb.ControllerOf(shep)) : std::string("None")) + "; view target " +
        (eb.GetViewTarget() ? eb.NameWithNumber(eb.GetViewTarget()) : std::string("None")));
}

// handback: Shepard back to the PlayerController, the squadmate back to the AI controller it had.
void Stage1Probe::HandBack() {
    EngineBridge& eb = EngineBridge::Get();
    APawn* shep = FindPawn("shepard");
    if (!shep || !m_possessed) { Log("Probe: handback: nothing possessed"); return; }
    const bool okShep = eb.PossessWithPlayerController(shep);
    bool okAI = false;
    if (m_possessedAI && !eb.IsPendingKill(m_possessedAI)) okAI = eb.PossessWithController(m_possessedAI, m_possessed);
    Log("Probe: handback: Shepard " + std::string(okShep ? "OK" : "FAILED") + ", " + eb.NameWithNumber(m_possessed) + " back to " +
        (m_possessedAI ? eb.NameWithNumber(m_possessedAI) : std::string("None")) + ": " + (okAI ? "OK" : "FAILED") + " (controller now " +
        (eb.ControllerOf(m_possessed) ? eb.NameWithNumber(eb.ControllerOf(m_possessed)) : std::string("None")) + ")");
    m_possessed = nullptr;
    m_possessedAI = nullptr;
}

// leader <tag|shepard>: BioBaseSquad.SetSquadLeader, ME1's own player-control switch (BioSeqAct_SetPlayerControlling).
void Stage1Probe::Leader(const std::string& tag) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* p = FindPawn(tag);
    UObject* squad = SquadOf(p);
    if (!p || !squad) { Log("Probe: leader " + tag + ": no pawn / squad"); return; }
    APawn* shep = FindPawn("shepard");
    Parms::SetSquadLeader l{ p, 0 };
    const bool called = eb.Call(squad, "SetSquadLeader", "BioBaseSquad", &l);
    Log("Probe: leader " + eb.NameWithNumber(p) + ": SetSquadLeader called " + std::to_string(called) + ", returned " +
        std::to_string(l.ReturnValue) + "; PlayerController now drives " + (eb.PlayerPawn() ? eb.NameWithNumber(eb.PlayerPawn()) : std::string("None")) +
        "; Shepard's controller " + (shep && eb.ControllerOf(shep) ? eb.NameWithNumber(eb.ControllerOf(shep)) + " (" + eb.Name(eb.ClassOf(eb.ControllerOf(shep))) + ")" : std::string("None")) +
        "; view target " + (eb.GetViewTarget() ? eb.NameWithNumber(eb.GetViewTarget()) : std::string("None")));
}


// ---- v0.16.8: Stage 1 run 4 probes (WORKLIST_2026-10-17 §2 one-PC combat, §4 ME1 items) ------------------------------
// The player squad's members (m_playerSquad.Members, stride 0x74 confirmed in game), Shepard included.
std::vector<APawn*> Stage1Probe::SquadMembers() {
    EngineBridge& eb = EngineBridge::Get();
    std::vector<APawn*> out;
    UObject* squad = SquadOf(nullptr);
    if (!squad || !eb.IsA(squad, "BioBaseSquad")) return out;
    auto& arr = Field<TArray<uint8_t>>(squad, BioBaseSquad_Members);
    for (int i = 0; arr.Data && i < arr.Count && i < 16; ++i) {
        APawn* m = *reinterpret_cast<APawn**>(arr.Data + i * size_t(0x74) + MemberData_SquadMember);
        if (m && IsValidReadPtr(m, 0x60) && !eb.IsPendingKill(m)) out.push_back(m);
    }
    return out;
}

// A pawn by tag/name, else any live object of this world whose name or path (or the end of its path) matches: an actor,
// or an actor factory (its first spawn point).
AActor* Stage1Probe::FindActor(const std::string& what, std::string* how) {
    EngineBridge& eb = EngineBridge::Get();
    if (APawn* p = FindPawn(what)) { if (how) *how = "pawn " + eb.NameWithNumber(p); return p; }
    const std::string want = Lower(what);
    TArray<UObject*>* objs = eb.GObjects();
    UClass* actor = eb.FindClass("Actor");
    UClass* fac = eb.FindClass("SeqAct_ActorFactory");
    for (int32_t i = 0; objs && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || eb.IsPendingKill(o) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        const bool isActor = eb.IsA(o, actor), isFac = !isActor && eb.IsA(o, fac);
        if (!isActor && !isFac) continue;
        if (Lower(eb.NameWithNumber(o)) != want) {
            const std::string path = Lower(eb.FullPath(o, 12));
            const bool tail = path.size() > want.size() && path.compare(path.size() - want.size(), want.size(), want) == 0 &&
                              path[path.size() - want.size() - 1] == '.';
            if (path != want && !tail) continue;
        }
        if (isActor) {
            if (Field<UObject*>(o, Actor_WorldInfo) != eb.WorldInfo()) continue;
            if (how) *how = std::string(eb.Name(eb.ClassOf(o))) + " " + eb.FullPath(o, 12);
            return o;
        }
        auto& sp = Field<TArray<UObject*>>(o, ActorFactory_SpawnPoints);
        for (int k = 0; sp.Data && k < sp.Count && k < 64; ++k)
            if (sp.Data[k] && !eb.IsPendingKill(sp.Data[k])) {
                if (how) *how = "spawn point " + eb.NameWithNumber(sp.Data[k]) + " of " + eb.FullPath(o, 12);
                return sp.Data[k];
            }
    }
    return nullptr;
}

// goto nearest: the nearest living hostile (Pawn.IsHostile from Shepard), else the nearest actor-factory spawn point
// (wildlife and waves that haven't spawned yet), so a command file needs no names.
AActor* Stage1Probe::NearestHostileOrSpawn(std::string* how) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = eb.PlayerPawn();
    if (!me) return nullptr;
    const std::vector<APawn*> squad = SquadMembers();
    AActor* best = nullptr;
    float bd = 1e18f;
    for (APawn* p : eb.CollectPawns()) {
        if (p == me || std::find(squad.begin(), squad.end(), p) != squad.end() || PawnIsDead(p)) continue;
        Parms::IsHostile h{ p, 0 };
        eb.Call(me, "IsHostile", "Pawn", &h);
        if (!h.ReturnValue) continue;
        const float d = (eb.Location(p) - eb.Location(me)).SizeSquared();
        if (d < bd) { bd = d; best = p; }
    }
    if (best) { if (how) *how = "nearest hostile " + eb.NameWithNumber(best); return best; }
    UClass* fac = eb.FindClass("SeqAct_ActorFactory");
    TArray<UObject*>* objs = eb.GObjects();
    UObject* bestFac = nullptr;
    for (int32_t i = 0; fac && objs && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !eb.IsA(o, fac) || eb.IsPendingKill(o) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        auto& sp = Field<TArray<UObject*>>(o, ActorFactory_SpawnPoints);
        for (int k = 0; sp.Data && k < sp.Count && k < 64; ++k) {
            UObject* a = sp.Data[k];
            if (!a || eb.IsPendingKill(a) || Field<UObject*>(a, Actor_WorldInfo) != eb.WorldInfo()) continue;
            const float d = (eb.Location(a) - eb.Location(me)).SizeSquared();
            if (d < bd) { bd = d; best = a; bestFac = o; }
        }
    }
    if (best && how) *how = "nearest spawn point " + eb.NameWithNumber(best) + " of " + eb.FullPath(bestFac, 12) + " (no living hostile)";
    return best;
}

// goto <tag|name|path|factory path|hub:<filter>> [units]: Shepard next to it (default 600 units, on the side he is on, facing
// it), then the squad beside him. v0.20.2 (WORKLIST_2026-10-27b item 3): hub:<filter> is a hub use's actor (what it uses or its
// path, as `cooptest hub list` shows them), found through the use rather than by name (the crew deck has several BioPawn_3), 250 units
// by default (a talk's reach is 600). SetLocation refuses spots inside geometry, so a few distances and heights are tried.
void Stage1Probe::Goto(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    std::istringstream in(args);
    std::string what;
    float dist = -1.0f;
    in >> what >> dist;
    APawn* me = eb.PlayerPawn();
    // v0.21.21 (me1-qa 001432: Flux's Quasar machines are BioInert actors goto can't name): `goto @x,y,z` moves our pawn to that
    // point (tried 40, 150 and 300 units above it, as for a target)
    if (!what.empty() && what[0] == '@') {
        float x = 0, y = 0, z = 0;
        if (!me || std::sscanf(what.c_str() + 1, "%f,%f,%f", &x, &y, &z) != 3) { Log("Probe: goto @x,y,z: no player pawn, or not three numbers"); return; }
        bool moved = false;
        for (float up : { 40.0f, 150.0f, 300.0f }) if ((moved = MoveTo(me, FVector(x, y, z + up)))) break;
        const FVector at = eb.Location(me);
        char b[160];
        std::snprintf(b, sizeof b, "Probe: goto @%.0f,%.0f,%.0f: %s; now at (%.0f, %.0f, %.0f)", x, y, z, moved ? "moved" : "REFUSED at every height", at.X, at.Y, at.Z);
        Log(b);
        return;
    }
    std::string how;
    const bool hub = Lower(what).rfind("hub:", 0) == 0;
    if (dist <= 0) dist = hub ? 250.0f : 600.0f;
    AActor* t = (me && !what.empty()) ? (hub ? PortKismet::Get().HubGotoTarget(what.substr(4), &how)
                                             : Lower(what) == "nearest" ? NearestHostileOrSpawn(&how) : FindActor(what, &how)) : nullptr;
    if (!t) {
        Log("Probe: goto <tag|name|path|factory path|hub:<filter>> [units]: " +
            (!me ? std::string("no player pawn") : hub ? "no hub use matching '" + what.substr(4) + "' with an actor here (see `cooptest hub list`)"
                                                       : "nothing called '" + what + "' here"));
        return;
    }
    const FVector tl = eb.Location(t), from = eb.Location(me);
    FVector dir = from - tl;
    dir.Z = 0;
    const float len = dir.Size2D();
    dir = len > 1.0f ? dir * (1.0f / len) : FVector(1, 0, 0);
    FVector dest;
    bool ok = false;
    for (float scale : { 1.0f, 0.6f, 1.5f }) {
        for (float up : { 40.0f, 150.0f, 300.0f }) {
            dest = tl + dir * (dist * scale);
            dest.Z = tl.Z + up;
            if ((ok = MoveTo(me, dest))) break;
        }
        if (ok) break;
    }
    if (UObject* pc = eb.PC()) {               // face the target (the PlayerController's rotation is the view)
        const double yaw = std::atan2(tl.Y - dest.Y, tl.X - dest.X) * 32768.0 / 3.14159265358979;
        Field<FRotator>(pc, Actor_Rotation).Yaw = static_cast<int32_t>(yaw);
    }
    const FVector side(-dir.Y, dir.X, 0);
    m_gotoBack.clear();
    m_gotoBack.emplace_back(me, from);
    // v0.21.170 (me2-code's ME2 v0.21.59, me2-qa 002112: a client's goto put its copy of the host's Shepard beside it, and a host
    // standing still sends no sample that moves it back): in a session a pawn another screen moves stays put (on a client every squad
    // pawn but ours is the host's; on the host, a pawn a client plays)
    NetManager& net = NetManager::Get();
    auto othersMove = [&](APawn* p) { return net.IsClient() || (net.IsHost() && PortSquad::Get().IsPlayerPawn(p)); };
    for (APawn* p : SquadMembers()) if (p != me && !othersMove(p)) m_gotoBack.emplace_back(p, eb.Location(p));
    m_gotoDest = dest;
    m_gotoWatchUntilMs = ok ? EngineBridge::NowMs() + 30000.0 : 0;
    m_gotoEpoch = eb.WorldEpoch();
    int moved = 0, n = 0, others = 0;
    for (APawn* p : SquadMembers()) {
        if (p == me) continue;
        if (othersMove(p)) { ++others; continue; }
        const float off = (n % 2 ? -150.0f : 150.0f) * static_cast<float>(1 + n / 2);
        ++n;
        if (MoveTo(p, dest + side * off + dir * 100.0f)) ++moved;
    }
    char b[260];
    // v0.20.77 (ME1 QA's 000936): name the pawn moved (a client plays its squadmate, not Shepard)
    snprintf(b, sizeof(b), ": %s, %s moved %.0f units, now %.0f from it; %d of %d squadmates moved beside it%s",
             ok ? "OK" : "SetLocation REFUSED every spot", eb.NameWithNumber(me).c_str(), (eb.Location(me) - from).Size(), (eb.Location(me) - tl).Size(), moved, n,
             others ? (" (" + std::to_string(others) + " moved by another screen left alone)").c_str() : "");
    Log("Probe: goto " + how + b);
}

// face <tag|name|path|nearest> [seconds]: turn our view (the PlayerController's rotation, yaw and pitch) and our pawn (yaw) at
// the target's middle, and keep them there for that long (default 5 s, 0 = once), so a held fire click lands on it. v0.20.25
// (000608: after `goto` the client's held clicks missed the hovering drone).
bool Stage1Probe::FaceOnce(bool log) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = eb.PlayerPawn();
    UObject* pc = eb.PC();
    AActor* t = m_faceTarget;
    if (!me || !pc || !t || !eb.IsLiveObject(t) || eb.IsPendingKill(t)) return false;
    const FVector eye = eb.Location(me) + FVector(0, 0, 60.0f), at = eb.Location(t);
    const FVector d = at - eye;
    const double flat = std::sqrt(static_cast<double>(d.X) * d.X + static_cast<double>(d.Y) * d.Y);
    const double k = 32768.0 / 3.14159265358979;
    const int32_t yaw = static_cast<int32_t>(std::atan2(d.Y, d.X) * k);
    const int32_t pitch = static_cast<int32_t>(std::atan2(d.Z, flat) * k);
    FRotator& view = Field<FRotator>(pc, Actor_Rotation);
    view.Yaw = yaw;
    view.Pitch = pitch;
    FRotator body = eb.Rotation(me);
    body.Yaw = yaw;
    Parms::SetRotation r{ { body.Pitch, body.Yaw, body.Roll }, 0 };
    eb.Call(me, "SetRotation", "Actor", &r);
    if (log) {
        char b[220];
        snprintf(b, sizeof(b), ": %.0f units away, %.0f %s our eye; view yaw %d, pitch %d (%.1f degrees)", d.Size(), std::fabs(d.Z),
                 d.Z < 0 ? "below" : "above", yaw, pitch, pitch * 180.0 / 32768.0);
        Log("Probe: face " + eb.NameWithNumber(t) + " (" + std::string(eb.Name(eb.ClassOf(me))) + " " + eb.NameWithNumber(me) + ")" + b);
    }
    return true;
}

void Stage1Probe::Face(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    std::istringstream in(args);
    std::string what;
    double s = 5.0;
    in >> what >> s;
    std::string how;
    AActor* t = what.empty() ? nullptr : Lower(what) == "nearest" ? NearestHostileOrSpawn(&how) : FindActor(what, &how);
    m_faceTarget = t;
    m_faceUntilMs = 0;
    if (!t || !FaceOnce(true)) {
        Log("Probe: face <tag|name|path|nearest> [seconds]: " + (!eb.PlayerPawn() || !eb.PC() ? std::string("no player pawn or controller")
                                                                 : "nothing called '" + what + "' here"));
        m_faceTarget = nullptr;
        return;
    }
    if (s > 0) {
        m_faceUntilMs = EngineBridge::NowMs() + std::min(s, 60.0) * 1000.0;
        m_faceEpoch = eb.WorldEpoch();
        Log("Probe: face: held on " + how + " for " + std::to_string(static_cast<int>(std::min(s, 60.0))) + " s");
    }
}

namespace PortGame { std::string FireStateLE1(APawn* pawn); }
namespace PortGame { std::string CameraModeLE1(); }   // v0.21.58 (PortGameLE1.cpp)

// fire [seconds|off]: hold our PlayerController's fire input (Controller.bFire) for that long (default 3 s, at most 30), as
// the fire key does; PortGameLE1 draws a possessed squadmate's weapon (v0.20.26). Logs the weapon's state at the start, 1 s
// in and at the end.
void Stage1Probe::Fire(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    APawn* me = eb.PlayerPawn();
    if (!pc || !me) { Log("Probe: fire: no player pawn or controller"); return; }
    if (Lower(args) == "off") { Field<uint8_t>(pc, Controller_bFire) = 0; m_fireUntilMs = 0; Log("Probe: fire: off"); return; }
    double s = args.empty() ? 3.0 : std::atof(args.c_str());
    if (s <= 0) s = 3.0;
    s = std::min(s, 30.0);
    Log("Probe: fire " + std::string(eb.Name(eb.ClassOf(me))) + " " + eb.NameWithNumber(me) + " for " + std::to_string(static_cast<int>(s)) +
        " s (before: " + PortGame::FireStateLE1(me) + ")");
    Field<uint8_t>(pc, Controller_bFire) = 1;
    m_fireStartMs = EngineBridge::NowMs();
    m_fireUntilMs = m_fireStartMs + s * 1000.0;
    m_fireMidLogged = false;
}

// v0.21.207 (E2450-1: the client's host Shepard black, weapons too, with the same light env, lights, channels and flags as a lit pawn's;
// sharing the lit pawn's env didn't help). Three probes, all `of shepard|<tag>`:
// raw: the whole memory of his pawn, light env (and its native state), mesh parts, weapons and materials, against the last `raw` and, for
//   parts of the same class, against ours; materials with their parameters. Run it while he is black and again when he is lit.
// swap: his body's first material and ours change places (again = back). He is lit and we are black: the material; no change: the lighting.
// redress: BioPawnBehavior.ForceAppearanceUpdate, which makes his parts and materials again.
namespace {
struct RawObj { std::string role; std::string cls; std::vector<uint32_t> d; };
std::map<std::string, RawObj> s_raw;
uint64_t s_rawEpoch = 0;

std::string RawDiff(const std::vector<uint32_t>& a, const std::vector<uint32_t>& b) {
    auto isPtr = [](const std::vector<uint32_t>& v, size_t i) { return i + 1 < v.size() && v[i + 1] >= 1 && v[i + 1] < 0x8000 && v[i] > 0x10000; };
    std::string t;
    int n = 0, ptrs = 0;
    for (size_t i = 0; i < a.size() && i < b.size(); ++i) {
        const bool pa = isPtr(a, i), pb = isPtr(b, i);
        if (pa && pb) { if (a[i] != b[i] || a[i + 1] != b[i + 1]) ++ptrs; ++i; continue; }
        if (a[i] == b[i]) continue;
        if (++n > 70) continue;
        float fa, fb;
        memcpy(&fa, &a[i], 4); memcpy(&fb, &b[i], 4);
        char l[96];
        const bool floats = (fa == 0.f || (std::fabs(fa) > 1e-4f && std::fabs(fa) < 1e7f)) && (fb == 0.f || (std::fabs(fb) > 1e-4f && std::fabs(fb) < 1e7f));
        if (floats) snprintf(l, sizeof l, " +%X %.3f>%.3f", static_cast<unsigned>(i * 4), fa, fb);
        else snprintf(l, sizeof l, " +%X %x>%x", static_cast<unsigned>(i * 4), a[i], b[i]);
        t += l;
    }
    return std::to_string(n) + " values, " + std::to_string(ptrs) + " pointers differ:" + t + (n > 70 ? " ..." : "");
}

std::vector<uint32_t> RawRead(const void* p, size_t size) {
    std::vector<uint32_t> v;
    size &= ~static_cast<size_t>(3);
    if (p && size >= 8 && size <= 0x4000 && IsValidReadPtr(p, size)) { v.resize(size / 4); memcpy(v.data(), p, size); }
    return v;
}

std::vector<RawObj> RawOf(APawn* p) {
    EngineBridge& eb = EngineBridge::Get();
    std::vector<RawObj> v;
    std::vector<UObject*> seen;
    auto add = [&](const std::string& role, UObject* o) {
        if (!o || !eb.IsLiveObject(o) || std::find(seen.begin(), seen.end(), o) != seen.end()) return false;
        seen.push_back(o);
        UClass* c = eb.ClassOf(o);
        v.push_back({ role, eb.Name(c), RawRead(o, static_cast<size_t>(Field<int32_t>(c, Struct_PropertySize))) });
        return true;
    };
    add("pawn", p);
    UObject* le = Field<UObject*>(p, BioPawn_LightEnv);
    if (add("env", le) && eb.IsA(le, "DynamicLightEnvironmentComponent")) v.push_back({ "envstate", "native", RawRead(Field<void*>(le, DynLightEnv_State), 0x300) });
    std::vector<std::pair<std::string, UObject*>> parts{ { "body", Field<UObject*>(p, Pawn_Mesh) } };
    auto& arr = Field<TArray<UObject*>>(p, BioPawn_Meshes);
    for (int i = 0; i < arr.Count && i < 16 && arr.Data; ++i) parts.push_back({ "part" + std::to_string(i), arr.Data[i] });
    if (le && eb.IsLiveObject(le)) {   // what else his env lights: the weapons on his back
        auto& aff = Field<TArray<UObject*>>(le, LightEnv_AffectedComponents);
        for (int i = 0; i < aff.Count && i < 16 && aff.Data; ++i) parts.push_back({ "lit" + std::to_string(i), aff.Data[i] });
    }
    for (const auto& pr : parts) {
        if (!add(pr.first, pr.second) || !eb.IsA(pr.second, "MeshComponent")) continue;
        auto& mats = Field<TArray<UObject*>>(pr.second, MeshComp_Materials);
        for (int i = 0; i < mats.Count && i < 2 && mats.Data; ++i) add(pr.first + ".mat" + std::to_string(i), mats.Data[i]);
    }
    return v;
}

std::string MaterialText(UObject* m) {
    EngineBridge& eb = EngineBridge::Get();
    if (!m || !eb.IsLiveObject(m)) return "none";
    std::string t = eb.NameWithNumber(m);
    if (!eb.IsA(m, "MaterialInstanceConstant")) return t + " (" + eb.Name(eb.ClassOf(m)) + ")";
    UObject* parent = Field<UObject*>(m, MIC_Parent);
    t += " parent " + (parent && eb.IsLiveObject(parent) ? eb.FullPath(parent, 3) : std::string("none")) + ";";
    char l[96];
    const auto& sc = Field<TArrayRaw>(m, MIC_ScalarParams);
    if (sc.Data && sc.Count > 0 && sc.Count < 64 && IsValidReadPtr(sc.Data, sc.Count * 0x1Cu))
        for (int i = 0; i < sc.Count; ++i) {
            const uint8_t* e = static_cast<const uint8_t*>(sc.Data) + i * 0x1C;
            snprintf(l, sizeof l, "=%.3f", *reinterpret_cast<const float*>(e + 0x18));
            t += " " + eb.FNameToString(*reinterpret_cast<const FNameRaw*>(e + 0x10)) + l;
        }
    const auto& ve = Field<TArrayRaw>(m, MIC_VectorParams);
    if (ve.Data && ve.Count > 0 && ve.Count < 64 && IsValidReadPtr(ve.Data, ve.Count * 0x28u))
        for (int i = 0; i < ve.Count; ++i) {
            const uint8_t* e = static_cast<const uint8_t*>(ve.Data) + i * 0x28;
            const float* c = reinterpret_cast<const float*>(e);
            snprintf(l, sizeof l, "=(%.3f %.3f %.3f %.3f)", c[0], c[1], c[2], c[3]);
            t += " " + eb.FNameToString(*reinterpret_cast<const FNameRaw*>(e + 0x20)) + l;
        }
    return t;
}

void ShepRaw(APawn* me, APawn* him) {
    EngineBridge& eb = EngineBridge::Get();
    if (s_rawEpoch != eb.WorldEpoch()) { s_raw.clear(); s_rawEpoch = eb.WorldEpoch(); }
    const bool first = s_raw.empty();
    std::map<std::string, RawObj> ours;
    if (eb.IsA(me, "BioPawn")) for (auto& o : RawOf(me)) ours[o.role] = o;
    for (auto& o : RawOf(him)) {
        const std::string head = "Probe: shepcopy raw: " + o.role + " (" + o.cls + ", " + std::to_string(o.d.size() * 4) + " bytes)";
        auto was = s_raw.find(o.role);
        if (was != s_raw.end() && was->second.cls == o.cls && was->second.d.size() == o.d.size()) Log(head + " since the last raw: " + RawDiff(was->second.d, o.d));
        else Log(head + (first ? ": first reading" : ": new since the last raw"));
        auto mine = ours.find(o.role);
        if (o.role != "pawn" && mine != ours.end() && mine->second.cls == o.cls && mine->second.d.size() == o.d.size()) Log(head + " ours>his: " + RawDiff(mine->second.d, o.d));
        s_raw[o.role] = o;
    }
    auto mats = [&](const char* who, APawn* p) {
        std::vector<UObject*> parts{ Field<UObject*>(p, Pawn_Mesh) };
        auto& arr = Field<TArray<UObject*>>(p, BioPawn_Meshes);
        for (int i = 0; i < arr.Count && i < 16 && arr.Data; ++i) parts.push_back(arr.Data[i]);
        UObject* le = Field<UObject*>(p, BioPawn_LightEnv);
        if (le && eb.IsLiveObject(le)) { auto& aff = Field<TArray<UObject*>>(le, LightEnv_AffectedComponents); for (int i = 0; i < aff.Count && i < 16 && aff.Data; ++i) parts.push_back(aff.Data[i]); }
        std::vector<UObject*> seen;
        for (UObject* c : parts) {
            if (!c || !eb.IsLiveObject(c) || !eb.IsA(c, "MeshComponent") || std::find(seen.begin(), seen.end(), c) != seen.end()) continue;
            seen.push_back(c);
            auto& m = Field<TArray<UObject*>>(c, MeshComp_Materials);
            for (int i = 0; i < m.Count && i < 2 && m.Data; ++i) Log(std::string("Probe: shepcopy raw: ") + who + " " + eb.NameWithNumber(c) + " material " + std::to_string(i) + ": " + MaterialText(m.Data[i]));
        }
    };
    mats("his", him);
    if (first && eb.IsA(me, "BioPawn")) mats("our", me);
}

// v0.21.209 (me1-qa 002509: black 20 s after his parts were lit by Kaidan's env; 002499: the client works out his light ~50x too weak
// while the host's own reading is normal; a short walk lights him): something at his spot may shadow him. near: every actor within
// 250 units of him (his own attachments too), hidden or not, with each primitive's shadow and hidden bits. unshade: those primitives
// (not his, not ours, not his attachments') stop casting shadows (CastShadow, dynamic, hidden), each re-attached; logged, not undone.
void ShepNear(APawn* me, APawn* him, bool unshade) {
    EngineBridge& eb = EngineBridge::Get();
    const FVector at = eb.Location(him);
    TArray<UObject*>* objs = eb.GObjects();
    UClass* actor = eb.FindClass("Actor");
    UClass* prim = eb.FindClass("PrimitiveComponent");
    int n = 0, changed = 0;
    for (int32_t i = 0; objs && actor && prim && i < objs->Count && n < 40; ++i) {
        UObject* o = objs->Data[i];
        if (!o || o == him || eb.IsPendingKill(o) || !eb.IsA(o, actor) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        if (Field<UObject*>(o, Actor_WorldInfo) != eb.WorldInfo()) continue;
        const float dist = (eb.Location(static_cast<AActor*>(o)) - at).Size();
        if (!(dist < 250.f)) continue;
        if (eb.IsA(o, "WorldInfo") || eb.IsA(o, "Controller")) continue;
        ++n;
        AActor* owner = Field<AActor*>(o, Actor_Owner);
        AActor* base = Field<AActor*>(o, Actor_Base);
        const bool his = owner == him || base == him;
        char b[200];
        snprintf(b, sizeof b, " (%s) %.0f units from him, hidden %d%s%s", eb.Name(eb.ClassOf(o)), dist,
                 (Field<uint32_t>(o, Actor_HiddenFlags) & Actor_bHidden) ? 1 : 0, o == me ? ", ours" : "", his ? ", his attachment" : "");
        std::string t = eb.FullPath(o, 4) + b + ":";
        const auto& comps = Field<TArray<UObject*>>(o, Actor_AllComponents);
        for (int k = 0; k < comps.Count && k < 24 && comps.Data; ++k) {
            UObject* c = comps.Data[k];
            if (!c || !eb.IsLiveObject(c) || !eb.IsA(c, prim)) continue;
            uint32_t& f = Field<uint32_t>(c, Primitive_LightFlags);
            snprintf(b, sizeof b, " %s[%08x%s%s]", eb.NameWithNumber(c).c_str(), f, (f & Primitive_bHiddenGame) ? " hiddengame" : "",
                     (f & Primitive_ShadowBits) ? " casts" : "");
            t += b;
            if (unshade && o != me && !his && (f & Primitive_ShadowBits)) {
                f &= ~Primitive_ShadowBits;
                Parms::ComponentForceUpdate fu{ 0u };
                if (eb.Call(c, "ForceUpdate", "ActorComponent", &fu)) ++changed;
                t += "->off";
            }
        }
        Log("Probe: shepcopy " + std::string(unshade ? "unshade" : "near") + ": " + t);
    }
    Log("Probe: shepcopy " + std::string(unshade ? "unshade" : "near") + ": " + std::to_string(n) + " actors within 250 units of him" +
        (unshade ? "; " + std::to_string(changed) + " primitives no longer cast shadows (not undone); take stills at 2 s and 10 s" : std::string()));
}

// v0.21.210 (002517: unshade left him black; 002493: his body is in no collision hash node, Kaidan's and Jenkins' in one; PortSquad
// turns the mirror's actor collision off). collide: his actor collision on (no blocking) and his parts back in the hash; not undone,
// the next mirror change sets it again. hold <s>: Actor.ForceUpdateComponents on him every tick for s seconds (his component flags stay 9,
// "needs a transform update", where Kaidan's body reads 1).
APawn* s_holdPawn = nullptr;
double s_holdUntilMs = 0;
int s_holdCalls = 0;

std::string OctreeText(APawn* p) {
    EngineBridge& eb = EngineBridge::Get();
    std::string t;
    std::vector<UObject*> parts{ Field<UObject*>(p, Pawn_Mesh) };
    auto& arr = Field<TArray<UObject*>>(p, BioPawn_Meshes);
    for (int i = 0; i < arr.Count && i < 16 && arr.Data; ++i) parts.push_back(arr.Data[i]);
    for (UObject* c : parts) {
        if (!c || !eb.IsLiveObject(c) || !eb.IsA(c, "PrimitiveComponent")) continue;
        t += " " + eb.NameWithNumber(c) + ":" + std::to_string(Field<TArrayRaw>(c, Primitive_OctreeNodes).Count) + "/" +
             std::to_string(Field<uint32_t>(c, ActorComponent_Flags));
    }
    char b[80];
    snprintf(b, sizeof b, "; actor collide flags %08x", Field<uint32_t>(p, Actor_CollideFlags));
    return t + b;
}

void ShepHoldTick(double now) {
    if (s_holdUntilMs <= 0) return;
    EngineBridge& eb = EngineBridge::Get();
    if (!s_holdPawn || !eb.IsLiveObject(s_holdPawn) || eb.IsPendingKill(s_holdPawn) || now >= s_holdUntilMs) {
        Log("Probe: shepcopy hold: done after " + std::to_string(s_holdCalls) + " calls; hash nodes/flags" +
            (s_holdPawn && eb.IsLiveObject(s_holdPawn) ? OctreeText(s_holdPawn) : std::string(" (gone)")));
        s_holdUntilMs = 0; s_holdPawn = nullptr;
        return;
    }
    Parms::ForceUpdateComponents fc{ 0u, 0u };
    if (eb.Call(s_holdPawn, "ForceUpdateComponents", "Actor", &fc)) ++s_holdCalls;
}

void ShepSwap(APawn* me, APawn* him) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* a = Field<UObject*>(me, Pawn_Mesh);
    UObject* b = Field<UObject*>(him, Pawn_Mesh);
    auto mat0 = [&](UObject* c) -> UObject* {
        if (!c || !eb.IsLiveObject(c) || !eb.IsA(c, "MeshComponent")) return nullptr;
        auto& m = Field<TArray<UObject*>>(c, MeshComp_Materials);
        return m.Count > 0 && m.Data && m.Data[0] && eb.IsLiveObject(m.Data[0]) ? m.Data[0] : nullptr;
    };
    UObject* ma = mat0(a);
    UObject* mb = mat0(b);
    if (!ma || !mb) { Log("Probe: shepcopy swap: a body without a material of its own; nothing done"); return; }
    Parms::MeshSetMaterial sa{}, sb{};
    sa.NewMaterial = mb; sb.NewMaterial = ma;
    const bool ok = eb.Call(a, "SetMaterial", "MeshComponent", &sa);
    const bool ok2 = eb.Call(b, "SetMaterial", "MeshComponent", &sb);
    Log("Probe: shepcopy swap: our body now " + MaterialText(mat0(a)) + (ok ? "" : " (call FAILED)"));
    Log("Probe: shepcopy swap: his body now " + MaterialText(mat0(b)) + (ok2 ? "" : " (call FAILED)") + "; take a screenshot, run it again to swap back");
}
// v0.21.217 (KNOWN_ISSUES: a co-op player's big health arc isn't that player's health): the HUD's native squad update
// (BioSFHandler_HUD.UpdateSquadStatusWidgets, image 0xb14590) sends UpdateSquadStatus1 (the big arc) for squad member m_nShepardIndex
// and 2/3 (the small bars) for m_nHench1Index/m_nHench2Index; SiftPlayerSquad (0xb0f940) sets them from the squad's own player
// (Shepard, our hidden copy of the host's on a client).
// v0.21.218 (me1-qa n58, 002647): swapping the fields in our tick was undone every frame (2326 swaps, 2325 undone in 55 s): the game
// sifts before each update. `shepcopy hudswap on` now hooks UpdateSquadStatusWidgets itself (MinHook): only for that call
// the member we play sits in the Shepard slot (Shepard in its old one), then the game's own numbers are put back, so the sift,
// the command menu and the power columns never see the swap. Our tick only finds which squad index we play (no engine call in the hook).
// v0.21.219 (me1-qa 002651: the hook sat on vtable slot 0x740, a bool getter on BioSFHandler_PCHUD, and never saw an update): the
// function at image +0xb14590 is hooked, once the live HUD's vtable is seen to hold it (the slot is logged; not found = no hook).
bool s_hudSwap = false, s_hudHooked = false;
UObject* s_swapHud = nullptr;
int32_t s_swapHudIndex = -1;
double s_swapScanMs = 0, s_swapLogMs = 0;
std::atomic<int32_t> s_swapMine{ -1 };   // the squad index of the member we play (-1: none)
std::atomic<int> s_swapCalls{ 0 }, s_swapDone{ 0 }, s_swapOther{ 0 };
UObject* s_swapHook = nullptr;           // the HUD object whose vtable we hooked (only that one is swapped)
using HudFn = void (*)(UObject*);
HudFn s_hudOrig = nullptr;
void HudUpdateDetour(UObject* self) {
    s_swapCalls.fetch_add(1, std::memory_order_relaxed);
    const int32_t mine = s_swapMine.load(std::memory_order_relaxed);
    if (!s_hudSwap || mine < 0 || self != s_swapHook) { s_hudOrig(self); return; }
    int32_t* idx = &Field<int32_t>(self, Hud_ShepardIndex);   // Shepard, hench 1, hench 2
    int k = idx[1] == mine ? 1 : idx[2] == mine ? 2 : 0;
    if (k == 0) { if (idx[0] != mine) s_swapOther.fetch_add(1, std::memory_order_relaxed); s_hudOrig(self); return; }
    const int32_t a = idx[0], b = idx[k];
    idx[0] = b; idx[k] = a;
    s_hudOrig(self);
    if (idx[0] == b && idx[k] == a) { idx[0] = a; idx[k] = b; }   // the game's own numbers back (unless the update itself changed them)
    s_swapDone.fetch_add(1, std::memory_order_relaxed);
}
UObject* SwapHud(double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (s_swapHud && eb.IsLiveAt(s_swapHud, s_swapHudIndex) && !eb.IsPendingKill(s_swapHud)) return s_swapHud;
    s_swapHud = nullptr;
    if (now - s_swapScanMs < 2000.0) return nullptr;
    s_swapScanMs = now;
    UClass* cls = eb.FindClass("BioSFHandler_HUD");
    TArray<UObject*>* objs = eb.GObjects();
    if (!cls || !objs || !objs->Data) return nullptr;
    for (int32_t i = 0; i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || eb.IsPendingKill(o) || !eb.IsA(o, cls) || eb.NameWithNumber(o).rfind("Default__", 0) == 0) continue;
        UObject* panel = Field<UObject*>(o, SFHandler_Panel);
        if (!panel || !eb.IsLiveObject(panel)) continue;
        s_swapHud = o; s_swapHudIndex = i;
    }
    return s_swapHud;
}
void HudSwapTick(double now) {
    if (!s_hudSwap) return;
    EngineBridge& eb = EngineBridge::Get();
    UObject* hud = SwapHud(now);
    APawn* me = eb.PlayerPawn();
    if (!hud || !me) { s_swapMine = -1; return; }
    if (!s_hudHooked) {
        s_hudHooked = true;   // one try per game run
        const uintptr_t exe = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
        void* target = reinterpret_cast<void*>(exe + RVA_HudUpdateSquadStatusWidgets);
        void* sift = reinterpret_cast<void*>(exe + RVA_HudSiftPlayerSquad);
        void* const* vt = *reinterpret_cast<void* const* const*>(hud);
        int slot = -1, siftSlot = -1;
        for (int k = 0; k < 0x400; ++k) {   // the HUD classes' vtables hold well under 1024 slots
            MEMORY_BASIC_INFORMATION mbi{};
            if ((k & 63) == 0 && (!VirtualQuery(vt + k, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT)) break;
            if (vt[k] == target && slot < 0) slot = k;
            if (vt[k] == sift && siftSlot < 0) siftSlot = k;
        }
        char line[260];
        if (slot < 0) {
            snprintf(line, sizeof line, "Probe: hudswap: %s's vtable doesn't hold UpdateSquadStatusWidgets (image +0x%llx; SiftPlayerSquad slot 0x%x, -1 = none): no hook",
                     eb.NameWithNumber(hud).c_str(), static_cast<unsigned long long>(RVA_HudUpdateSquadStatusWidgets), siftSlot < 0 ? -1 : siftSlot * 8);
            Log(line);
            s_hudSwap = false;
            return;
        }
        const MH_STATUS st = MH_CreateHook(target, reinterpret_cast<void*>(&HudUpdateDetour), reinterpret_cast<void**>(&s_hudOrig));
        const MH_STATUS en = st == MH_OK ? MH_EnableHook(target) : st;
        snprintf(line, sizeof line, "Probe: hudswap: hook of %s's UpdateSquadStatusWidgets (image +0x%llx, vtable slot 0x%x, SiftPlayerSquad slot 0x%x, -1 = none): %s",
                 eb.NameWithNumber(hud).c_str(), static_cast<unsigned long long>(RVA_HudUpdateSquadStatusWidgets), slot * 8, siftSlot < 0 ? -1 : siftSlot * 8,
                 en == MH_OK ? "in place" : ("FAILED " + std::to_string(en)).c_str());
        Log(line);
        if (en != MH_OK) { s_hudSwap = false; s_hudOrig = nullptr; return; }
    }
    if (!s_hudOrig) return;
    s_swapHook = hud;
    UObject* squad = Field<UObject*>(hud, Hud_PlayerSquad);
    if (!squad || !eb.IsLiveObject(squad)) { s_swapMine = -1; return; }
    const int32_t* idx = &Field<int32_t>(hud, Hud_ShepardIndex);   // the game's own numbers here (the hook puts them back)
    int32_t mine = -1;
    for (int k = 0; k < 3 && mine < 0; ++k) {
        if (idx[k] < 0) continue;
        Parms::GetMember gm{ idx[k], nullptr };
        if (eb.Call(squad, "GetMember", "BioBaseSquad", &gm) && gm.ReturnValue == me) mine = idx[k];
    }
    if (mine != s_swapMine.load()) {
        Log("Probe: hudswap: we play squad member " + std::to_string(mine) + " (" + eb.NameWithNumber(me) + "); the HUD's slots " + std::to_string(idx[0]) + "/" +
            std::to_string(idx[1]) + "/" + std::to_string(idx[2]) + (mine == idx[0] ? " (already the Shepard slot: nothing to swap)" : ""));
        s_swapMine = mine;
    }
    if (now - s_swapLogMs > 5000.0) {
        s_swapLogMs = now;
        Log("Probe: hudswap: the HUD's squad update ran " + std::to_string(s_swapCalls.load()) + " time(s), " + std::to_string(s_swapDone.load()) +
            " with the member we play in the Shepard slot, " + std::to_string(s_swapOther.load()) + " with it in no slot; slots now " + std::to_string(idx[0]) + "/" +
            std::to_string(idx[1]) + "/" + std::to_string(idx[2]));
    }
}

} // namespace

// v0.20.33: shepcopy spawns a copy of our Shepard (our class, its archetype as the template since v0.20.34) 250 units ahead, collision off;
// "follow [s]" moves it beside us every tick with ApplyPuppetTransform (our velocity), "remove" destroys it.
void Stage1Probe::ShepCopy(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    std::istringstream in(args);
    std::string what; double s = 30;
    in >> what >> s;
    what = Lower(what);
    // v0.20.34 (000660): our live pawn as the template recursed in the spawn until the stack ran out; the template is its
    // archetype now (as ME3's WalkBodies), "shepcopy class" spawns the class default.
    // v0.20.37 (000665): the class default crashed reading null+0x190 inside the spawn: ME1's Actor.Spawn takes the pawn's look from
    // its pActorType (BioSPGame.SpawnPawn passes the BioActorType there, never an actor template), which we left empty. Our own
    // behavior's actor type goes there now; "shepcopy hench" spawns BioSPGame.DefaultHenchPawnClass (SpawnPawn's non-player class).
    const bool classDefault = what == "class";
    const bool hench = what == "hench";
    const bool live = m_shepCopy && eb.WorldEpoch() == m_shepCopyEpoch && eb.IsLiveObject(m_shepCopy) && !eb.IsPendingKill(m_shepCopy);
    if (!live) m_shepCopy = nullptr;
    if (what == "remove") {
        if (!m_shepCopy) { Log("Probe: shepcopy: no copy"); return; }
        Parms::BoolReturn d{};
        eb.Call(m_shepCopy, "Destroy", "Actor", &d);
        Log("Probe: shepcopy: " + eb.NameWithNumber(m_shepCopy) + " destroyed");
        m_shepCopy = nullptr; m_shepFollowUntilMs = 0;
        return;
    }
    if (what == "follow") {
        if (!m_shepCopy) { Log("Probe: shepcopy follow: no copy (run shepcopy first)"); return; }
        s = std::max(1.0, std::min(s, 300.0));
        m_shepFollowUntilMs = EngineBridge::NowMs() + s * 1000.0;
        m_shepNextLogMs = 0;
        Log("Probe: shepcopy: " + eb.NameWithNumber(m_shepCopy) + " follows us for " + std::to_string(static_cast<int>(s)) + " s");
        return;
    }
    // v0.21.215 (me1-qa n55, 002574, E2450-1): `touchlet <trigger name>|all|none`: that trigger's Touch/UnTouch by our copy of the host's
    // Shepard runs here (LE1 EngineBridgeGame skips them all otherwise); with `collide off` / `collide` after it, which one lights him?
    if (what == "hudswap") {   // v0.21.217
        std::string how;
        std::istringstream in4(args);
        in4 >> how >> how;
        s_hudSwap = how != "off";
        s_swapCalls = 0; s_swapDone = 0; s_swapOther = 0; s_swapMine = -1;
        Log(std::string("Probe: shepcopy hudswap ") + (s_hudSwap ? "on: during the HUD's squad update the member we play sits in the Shepard slot (the big arc)" : "off (the hook stays, it swaps nothing)"));
        return;
    }
    if (what == "touchlet") {
        std::string name;
        std::istringstream in3(args);
        in3 >> name >> name;   // "touchlet", then the name (`in` failed reading it as seconds)
        g_mirrorTouchLet = (name == "none") ? std::string() : name;
        Log("Probe: shepcopy touchlet: " + (g_mirrorTouchLet.empty() ? std::string("every touch by the mirror skipped again") : "touches of " + g_mirrorTouchLet + " by the mirror run"));
        return;
    }
    // v0.21.204 (me1-qa 002450, E2450-1: the client's Shepard pure black at Eden Prime's start): `look|light [share|rebind|reset] of shepard|<tag>`
    // compares that pawn with ours instead of a spawned copy; "fix" is refused there (it would give him our squadmate's mesh)
    if (const size_t of = args.find(" of "); of != std::string::npos && (what == "look" || what == "light" || what == "raw" || what == "swap" || what == "redress" || what == "near" || what == "unshade" || what == "collide" || what == "hold" || what == "refresh")) {
        const std::string who = args.substr(of + 4);
        std::string how, opt, w2;
        std::istringstream in2(args.substr(0, of));
        in2 >> w2 >> opt;
        AActor* a = Lower(who) == "shepard" ? PortSquad::Get().LocalShepard() : FindActor(who, &how);
        APawn* me = eb.PlayerPawn();
        if (!me || !a || a == me || !eb.IsA(a, "BioPawn")) { Log("Probe: shepcopy " + what + " of " + who + ": no such BioPawn (or it is ours)"); return; }
        if (Lower(opt) == "fix") { Log("Probe: shepcopy look fix of " + who + ": not on a living pawn"); return; }
        Log("Probe: shepcopy " + what + (opt.empty() ? "" : " " + opt) + ": 'the copy' below is " + eb.NameWithNumber(a));
        if ((what == "swap" || what == "raw") && !eb.IsA(me, "BioPawn")) { Log("Probe: shepcopy " + what + ": we play no BioPawn"); return; }
        if (what == "raw") ShepRaw(me, static_cast<APawn*>(a));
        else if (what == "near" || what == "unshade") ShepNear(me, static_cast<APawn*>(a), what == "unshade");
        else if (what == "collide") {
            APawn* him = static_cast<APawn*>(a);
            Log("Probe: shepcopy collide: before, hash nodes/flags" + OctreeText(him));
            // v0.21.211 (002529: collide lit him in 2 s): "collide off" turns it off again, as the mirror code has it: does he stay lit?
            const bool off = Lower(opt) == "off";
            Parms::SetCollision sc{ off ? 0u : 1u, 0u, 0u };
            const bool ok = eb.Call(him, "SetCollision", "Actor", &sc);
            Parms::ForceUpdateComponents fc{ 1u, 0u };
            eb.Call(him, "ForceUpdateComponents", "Actor", &fc);
            Log(std::string("Probe: shepcopy collide: SetCollision(") + (off ? "off" : "on, no blocking") + ") " + (ok ? "called" : "FAILED") + "; now" +
                OctreeText(him) + "; take stills at 2 s and 10 s");
        } else if (what == "refresh") {
            // v0.21.212 (002536: black again with collision off, lit after a walk with it off; 002493 k4b: his body back in the hash
            // after a walk with collision off): which engine path puts his parts back while his collision stays off?
            // coll = ForceUpdateComponents(collision update); move = Actor.Move up 1 and back; smooth = MoveSmooth the same
            APawn* him = static_cast<APawn*>(a);
            const std::string how = Lower(opt);
            Log("Probe: shepcopy refresh " + how + ": before, hash nodes/flags" + OctreeText(him));
            int ok = 0;
            if (how == "coll") {
                Parms::ForceUpdateComponents fc{ 1u, 0u };
                if (eb.Call(him, "ForceUpdateComponents", "Actor", &fc)) ++ok;
            } else if (how == "move" || how == "smooth") {
                const char* fn = how == "move" ? "Move" : "MoveSmooth";
                Parms::SetLocation up{ { 0.f, 0.f, 1.f }, 0 }, down{ { 0.f, 0.f, -1.f }, 0 };
                if (eb.Call(him, fn, "Actor", &up) && up.ReturnValue) ++ok;
                if (eb.Call(him, fn, "Actor", &down) && down.ReturnValue) ++ok;
            } else if (how == "set" || how == "step") {
                // v0.21.213 (002550: coll, move and smooth left him black): SetLocation, as the puppet code places him when the host walks.
                // set = 20 units aside and back in one tick; step = 20 units aside only (the puppet code puts him back at the host's spot)
                const FVector at = eb.Location(him);
                Parms::SetLocation aside{ { at.X + 20.f, at.Y, at.Z }, 0 };
                if (eb.Call(him, "SetLocation", "Actor", &aside) && aside.ReturnValue) ++ok;
                if (how == "set") {
                    Parms::SetLocation back{ { at.X, at.Y, at.Z }, 0 };
                    if (eb.Call(him, "SetLocation", "Actor", &back) && back.ReturnValue) ++ok;
                }
            } else { Log("Probe: shepcopy refresh: coll|move|smooth|set|step"); return; }
            Log("Probe: shepcopy refresh " + how + ": " + std::to_string(ok) + " call(s) took; now" + OctreeText(him) + "; take stills at 2 s and 10 s");
        } else if (what == "hold") {
            double sec = 10;
            try { if (!opt.empty()) sec = std::stod(opt); } catch (...) {}
            sec = std::max(1.0, std::min(sec, 60.0));
            s_holdPawn = static_cast<APawn*>(a); s_holdCalls = 0;
            s_holdUntilMs = EngineBridge::NowMs() + sec * 1000.0;
            Log("Probe: shepcopy hold: ForceUpdateComponents on " + eb.NameWithNumber(a) + " every tick for " + std::to_string(static_cast<int>(sec)) +
                " s; before, hash nodes/flags" + OctreeText(s_holdPawn) + "; take stills during it");
        }
        else if (what == "swap") ShepSwap(me, static_cast<APawn*>(a));
        else if (what == "redress") {
            UObject* beh = Field<UObject*>(a, BioPawn_Behavior);
            const bool ok = beh && eb.IsLiveObject(beh) && eb.IsA(beh, "BioPawnBehavior") && eb.Call(beh, "ForceAppearanceUpdate", "BioPawnBehavior", nullptr);
            Log(std::string("Probe: shepcopy redress: ForceAppearanceUpdate ") + (ok ? "called" : "not called") + "; take a screenshot in 2 s");
        }
        else if (what == "look") ShepLook(me, static_cast<APawn*>(a), false);
        else ShepLight(me, static_cast<APawn*>(a), Lower(opt));
        return;
    }
    if (what == "look") {   // v0.20.39 (000671: the copy drew all black): its mesh parts against ours; "look fix" copies ours over
        if (!m_shepCopy) { Log("Probe: shepcopy look: no copy (run shepcopy first)"); return; }
        APawn* me = eb.PlayerPawn();
        if (!me) { Log("Probe: shepcopy look: no player pawn"); return; }
        std::istringstream in2(args);
        std::string w2, opt;
        in2 >> w2 >> opt;
        ShepLook(me, m_shepCopy, Lower(opt) == "fix");
        return;
    }
    if (what == "light" || what == "turn") {   // v0.20.40 (000681: still black with our mesh and materials): the light environments
        if (!m_shepCopy) { Log("Probe: shepcopy " + what + ": no copy (run shepcopy first)"); return; }
        APawn* me = eb.PlayerPawn();
        if (!me) { Log("Probe: shepcopy " + what + ": no player pawn"); return; }
        std::istringstream in2(args);
        std::string w2, opt;
        in2 >> w2 >> opt;
        if (what == "turn") {   // face our pawn (+ deg)
            const FVector a = eb.Location(m_shepCopy), b = eb.Location(me);
            double deg = 0;
            try { if (!opt.empty()) deg = std::stod(opt); } catch (...) {}
            const double yaw = std::atan2(b.Y - a.Y, b.X - a.X) + deg * 3.141592653589793 / 180.0;
            const FRotator r = eb.Rotation(m_shepCopy);
            Parms::SetRotation sr{ { r.Pitch, static_cast<int32_t>(yaw * 65536.0 / 6.283185307179586), r.Roll }, 0 };
            eb.Call(m_shepCopy, "SetRotation", "Actor", &sr);
            Log("Probe: shepcopy turn: " + eb.NameWithNumber(m_shepCopy) + " faces us" + (deg != 0 ? " + " + opt + " deg" : std::string("")));
            return;
        }
        ShepLight(me, m_shepCopy, Lower(opt));
        return;
    }
    if (m_shepCopy) { Log("Probe: shepcopy: " + eb.NameWithNumber(m_shepCopy) + " is already there (shepcopy remove first)"); return; }
    APawn* me = eb.PlayerPawn();
    if (!me) { Log("Probe: shepcopy: no player pawn"); return; }
    const FVector l = eb.Location(me);
    const FRotator r = eb.Rotation(me);
    const double yaw = r.Yaw * 6.283185307179586 / 65536.0;
    UObject* actorType = PortGame::ActorTypeOf(me);
    if (!actorType) { Log("Probe: shepcopy: our pawn has no actor type (m_oBehavior.m_oActorType); not spawning"); return; }
    UClass* cls = eb.ClassOf(me);
    if (hench) {
        UObject* wi = eb.WorldInfo();
        UObject* game = wi ? Field<UObject*>(wi, WorldInfo_Game) : nullptr;
        cls = (game && eb.IsA(game, "BioSPGame")) ? Field<UClass*>(game, BioSPGame_DefaultHenchPawnClass) : nullptr;
        if (!cls) { Log("Probe: shepcopy hench: no BioSPGame.DefaultHenchPawnClass"); return; }
    }
    Parms::ActorSpawn sp{};
    sp.SpawnClass = cls;
    sp.SpawnLocation = { static_cast<float>(l.X + 250.0 * std::cos(yaw)), static_cast<float>(l.Y + 250.0 * std::sin(yaw)), l.Z };
    sp.SpawnRotation = { r.Pitch, r.Yaw + 32768, r.Roll };
    UObject* arch = classDefault ? nullptr : Field<UObject*>(me, Object_ObjectArchetype);
    if (arch && strncmp(eb.Name(arch), "Default__", 9) == 0) arch = nullptr;
    sp.ActorTemplate = arch;
    sp.pActorType = actorType;
    sp.bNoCollisionFail = 1;
    Log("Probe: shepcopy: spawning " + std::string(eb.Name(cls)) + " with template " + (arch ? eb.FullPath(arch, 16) : std::string("the class default")) +
        " and actor type " + eb.FullPath(actorType, 16) + " (" + eb.Name(eb.ClassOf(actorType)) + ")");
    const bool called = eb.Call(me, "Spawn", "Actor", &sp);
    APawn* copy = static_cast<APawn*>(sp.ReturnValue);
    if (eb.PlayerPawn() != me) Log("Probe: shepcopy: WARNING our pawn changed to " + eb.NameWithNumber(eb.PlayerPawn()));
    if (!copy) { Log(std::string("Probe: shepcopy: Spawn ") + (called ? "returned None" : "call failed") + " (class " + eb.Name(cls) + ")"); return; }
    Log("Probe: shepcopy: spawned " + eb.NameWithNumber(copy) + "; its actor type " + (PortGame::ActorTypeOf(copy) ? eb.FullPath(PortGame::ActorTypeOf(copy), 16) : std::string("none")));
    // as BioSPGame.SpawnPawn/SpawnPlayer: bIsFemale from the type, then the behavior's ForceAppearanceUpdate
    uint32_t& cf = Field<uint32_t>(copy, Pawn_PickupFlags);
    cf = (cf & ~Pawn_bIsFemale) | (Field<uint32_t>(me, Pawn_PickupFlags) & Pawn_bIsFemale);
    UObject* cbeh = eb.IsA(copy, "BioPawn") ? Field<UObject*>(copy, BioPawn_Behavior) : nullptr;
    if (cbeh && eb.IsA(cbeh, "BioPawnBehavior")) {
        const bool upd = eb.Call(cbeh, "ForceAppearanceUpdate", "BioPawnBehavior", nullptr);
        Log(std::string("Probe: shepcopy: ForceAppearanceUpdate ") + (upd ? "called" : "call failed"));
    } else Log("Probe: shepcopy: the copy has no BioPawnBehavior (no appearance update)");
    Field<FNameRaw>(copy, Actor_Tag) = Field<FNameRaw>(eb.ClassOf(copy), Object_Name);   // not our Shepard's tag
    Parms::SetCollision sc{ 0u, 0u, 0u };
    eb.Call(copy, "SetCollision", "Actor", &sc);
    Parms::SetHidden sh{ 0u };   // our Shepard is hidden in a client's hubs; the template would pass that on
    eb.Call(copy, "SetHidden", "Actor", &sh);
    AController* c = eb.ControllerOf(copy);
    if (c == eb.PC()) { Field<AController*>(copy, Pawn_Controller) = nullptr; c = nullptr; }   // a template copy can carry our PC
    m_shepCopy = copy;
    m_shepCopyEpoch = eb.WorldEpoch();
    const FVector cl = eb.Location(copy);
    char b[200];
    snprintf(b, sizeof b, " at (%.0f, %.0f, %.0f), %.0f units from us, physics %u, hidden %d", cl.X, cl.Y, cl.Z, (cl - l).Size(),
             Field<uint8_t>(copy, Actor_Physics), (Field<uint32_t>(copy, Actor_HiddenFlags) & Actor_bHidden) ? 1 : 0);
    Log("Probe: shepcopy: " + eb.NameWithNumber(copy) + " (" + eb.Name(eb.ClassOf(copy)) + ", template " + (arch ? eb.Name(arch) : "class default") + ", female " +
        ((Field<uint32_t>(copy, Pawn_PickupFlags) & Pawn_bIsFemale) ? "1" : "0") + ")" + b +
        ", controller " + (c ? eb.Name(eb.ClassOf(c)) : "none") + "; take a screenshot (face, armour), then shepcopy follow 30 and walk");
}

// v0.20.39: a pawn's mesh parts (Pawn.Mesh, m_aoMeshes, head/hair/headgear/visor/faceplate) against ours, part by part: the skeletal
// mesh, the materials, the light environment (on or off), the lighting channels. "fix" gives the copy our mesh, materials and channels
// per part and turns its light environments on.
void Stage1Probe::ShepLook(APawn* me, APawn* copy, bool fix) {
    EngineBridge& eb = EngineBridge::Get();
    auto parts = [&](APawn* p) {
        std::vector<std::pair<std::string, UObject*>> v;
        v.push_back({ "Mesh", Field<UObject*>(p, Pawn_Mesh) });
        if (eb.IsA(p, "BioPawn")) {
            auto& arr = Field<TArray<UObject*>>(p, BioPawn_Meshes);
            for (int i = 0; i < arr.Count && i < 16 && arr.Data; ++i) v.push_back({ "m_aoMeshes[" + std::to_string(i) + "]", arr.Data[i] });
            static const char* kNames[] = { "Head", "Hair", "HeadGear", "Visor", "FacePlate" };
            for (int i = 0; i < 5; ++i) v.push_back({ kNames[i], Field<UObject*>(p, BioPawn_HeadMesh + 8 * i) });
        }
        return v;
    };
    auto lightEnvText = [&](UObject* le) {
        if (!le || !eb.IsLiveObject(le)) return std::string("none");
        return eb.NameWithNumber(le) + ((Field<uint32_t>(le, LightEnv_Flags) & LightEnv_bEnabled) ? " on" : " OFF");
    };
    auto describe = [&](UObject* c) {
        if (!c) return std::string("none");
        if (!eb.IsLiveObject(c)) return std::string("not live");
        char ch[16];
        snprintf(ch, sizeof ch, "%08x", Field<uint32_t>(c, Primitive_LightingChannels));
        UObject* mesh = eb.IsA(c, "SkeletalMeshComponent") ? Field<UObject*>(c, SkelMeshComp_SkeletalMesh) : nullptr;
        std::string t = eb.NameWithNumber(c) + ": mesh " + (mesh ? std::string(eb.Name(mesh)) : std::string("none")) + ", light env " +
                        lightEnvText(Field<UObject*>(c, Primitive_LightEnvironment)) + ", channels " + ch;
        if (eb.IsA(c, "MeshComponent")) {
            auto& mats = Field<TArray<UObject*>>(c, MeshComp_Materials);
            t += ", materials " + std::to_string(mats.Count) + " [";
            for (int i = 0; i < mats.Count && i < 6 && mats.Data; ++i)
                t += std::string(i ? ", " : "") + (mats.Data[i] ? eb.FullPath(mats.Data[i], 3) : std::string("None"));
            t += "]";
        }
        return t;
    };
    auto enableLightEnv = [&](UObject* le) {
        if (!le || !eb.IsLiveObject(le) || (Field<uint32_t>(le, LightEnv_Flags) & LightEnv_bEnabled)) return false;
        Parms::BoolParm en{ 1u };
        return eb.Call(le, "SetEnabled", "LightEnvironmentComponent", &en);
    };
    UObject* ourLe = eb.IsA(me, "BioPawn") ? Field<UObject*>(me, BioPawn_LightEnv) : nullptr;
    UObject* itsLe = eb.IsA(copy, "BioPawn") ? Field<UObject*>(copy, BioPawn_LightEnv) : nullptr;
    Log("Probe: shepcopy look: our pawn's light env " + lightEnvText(ourLe) + ", the copy's " + lightEnvText(itsLe));
    const auto ours = parts(me), its = parts(copy);
    for (size_t i = 0; i < std::max(ours.size(), its.size()); ++i) {
        const std::string label = i < ours.size() ? ours[i].first : its[i].first;
        UObject* a = i < ours.size() ? ours[i].second : nullptr;
        UObject* b = i < its.size() ? its[i].second : nullptr;
        Log("Probe: shepcopy look: " + label + ": ours " + describe(a));
        Log("Probe: shepcopy look: " + label + ": copy " + describe(b));
        if (!fix || !a || !b || !eb.IsLiveObject(a) || !eb.IsLiveObject(b)) continue;
        int done = 0;
        if (eb.IsA(a, "SkeletalMeshComponent") && eb.IsA(b, "SkeletalMeshComponent")) {
            UObject* m = Field<UObject*>(a, SkelMeshComp_SkeletalMesh);
            if (m && m != Field<UObject*>(b, SkelMeshComp_SkeletalMesh)) {
                Parms::SetSkeletalMesh sm{};
                sm.NewMesh = m;
                if (eb.Call(b, "SetSkeletalMesh", "SkeletalMeshComponent", &sm)) ++done;
            }
        }
        if (eb.IsA(a, "MeshComponent") && eb.IsA(b, "MeshComponent")) {
            auto& mats = Field<TArray<UObject*>>(a, MeshComp_Materials);
            for (int k = 0; k < mats.Count && k < 16 && mats.Data; ++k) {
                Parms::MeshSetMaterial st{};
                st.ElementIndex = k;
                st.NewMaterial = mats.Data[k];
                if (eb.Call(b, "SetMaterial", "MeshComponent", &st)) ++done;
            }
        }
        Parms::SetLightingChannels lc{ Field<uint32_t>(a, Primitive_LightingChannels) };
        if (eb.Call(b, "SetLightingChannels", "PrimitiveComponent", &lc)) ++done;
        if (enableLightEnv(Field<UObject*>(b, Primitive_LightEnvironment))) ++done;
        Log("Probe: shepcopy look fix: " + label + ": " + std::to_string(done) + " calls made; now " + describe(b));
    }
    if (fix) {
        enableLightEnv(itsLe);
        Log("Probe: shepcopy look fix: done (the copy's light env " + lightEnvText(itsLe) + "); take a screenshot of the copy (face it first)");
    }
}

// v0.20.40: our pawn's and the copy's light environments (the native state, lights, affected components, ambient settings) and each
// part's light flags. "reset": the copy's light environments off and on, ForceUpdate on them and on every part, the actor's
// ForceUpdateComponents. "share": every part of the copy lit by OUR light environment (if it lights then, the copy's own is the cause).
void Stage1Probe::ShepLight(APawn* me, APawn* copy, const std::string& opt) {
    EngineBridge& eb = EngineBridge::Get();
    auto parts = [&](APawn* p) {
        std::vector<std::pair<std::string, UObject*>> v;
        v.push_back({ "Mesh", Field<UObject*>(p, Pawn_Mesh) });
        if (eb.IsA(p, "BioPawn")) {
            auto& arr = Field<TArray<UObject*>>(p, BioPawn_Meshes);
            for (int i = 0; i < arr.Count && i < 16 && arr.Data; ++i) v.push_back({ "m_aoMeshes[" + std::to_string(i) + "]", arr.Data[i] });
        }
        return v;
    };
    auto leText = [&](UObject* le) {
        if (!le || !eb.IsLiveObject(le)) return std::string("none");
        char b[400];
        const auto& aff = Field<TArray<UObject*>>(le, LightEnv_AffectedComponents);
        UObject* owner = Field<UObject*>(le, ActorComponent_Owner);
        UObject* dom = Field<UObject*>(le, LightEnv_DominantLight);
        std::string t = eb.NameWithNumber(le) + " (" + eb.Name(eb.ClassOf(le)) + ", owner " + (owner ? eb.NameWithNumber(owner) : std::string("none")) +
                        ", dominant " + (dom ? eb.FullPath(dom, 3) : std::string("none")) + ")";
        snprintf(b, sizeof b, ": enabled-flags %08x, component flags %08x, %d affected", Field<uint32_t>(le, LightEnv_Flags),
                 Field<uint32_t>(le, ActorComponent_Flags), aff.Count);
        t += b;
        for (int i = 0; i < aff.Count && i < 8 && aff.Data; ++i)   // v0.20.41: which parts it lights
            t += std::string(i ? ", " : " [") + (aff.Data[i] ? eb.NameWithNumber(aff.Data[i]) : std::string("None"));
        if (aff.Count > 0) t += "]";
        if (eb.IsA(le, "DynamicLightEnvironmentComponent")) {
            const auto& lights = Field<TArray<UObject*>>(le, DynLightEnv_Lights);
            const float* sc = &Field<float>(le, DynLightEnv_AmbientShadowColor);
            const float* gl = &Field<float>(le, DynLightEnv_AmbientGlow);
            snprintf(b, sizeof b, ", state %s, %d lights, flags %08x, quality %u, ambient scalar %.2f, shadow colour (%.2f %.2f %.2f), glow (%.2f %.2f %.2f)",
                     Field<void*>(le, DynLightEnv_State) ? "set" : "NULL", lights.Count, Field<uint32_t>(le, DynLightEnv_Flags),
                     Field<uint8_t>(le, DynLightEnv_Quality), Field<float>(le, DynLightEnv_AmbientScalar), sc[0], sc[1], sc[2], gl[0], gl[1], gl[2]);
            t += b;
            for (int i = 0; i < lights.Count && i < 4 && lights.Data; ++i) t += std::string(i ? ", " : " [") + (lights.Data[i] ? eb.FullPath(lights.Data[i], 3) : std::string("None"));
            if (lights.Count > 0) t += "]";
            // v0.20.42 (000691): the env's update settings and its owner's last render against the world's time
            const float* ob = &Field<float>(le, DynLightEnv_OverriddenBounds);
            const float* bo = &Field<float>(le, DynLightEnv_BoundsOffset);
            UObject* wi = eb.WorldInfo();
            snprintf(b, sizeof b, "; overridden bounds (%.0f %.0f %.0f) r %.0f, offset (%.0f %.0f %.0f), invisible update %.2f, min full %.2f, light distance %.0f, owner rendered %.2f (now %.2f)",
                     ob[0], ob[1], ob[2], ob[6], bo[0], bo[1], bo[2], Field<float>(le, DynLightEnv_InvisibleUpdateTime),
                     Field<float>(le, DynLightEnv_MinTimeBetweenFullUpdates), Field<float>(le, DynLightEnv_LightDistance),
                     owner && eb.IsLiveObject(owner) ? Field<float>(owner, Actor_LastRenderTime) : -1.f, wi ? Field<float>(wi, WorldInfo_TimeSeconds) : -1.f);
            t += b;
        }
        return t;
    };
    // v0.20.42: one line per light of an env (its own composite lights): in the scene, on, brightness, colour, channels, env
    auto logLights = [&](const char* who, UObject* le) {
        if (!le || !eb.IsLiveObject(le) || !eb.IsA(le, "DynamicLightEnvironmentComponent")) return;
        const auto& lights = Field<TArray<UObject*>>(le, DynLightEnv_Lights);
        for (int i = 0; i < lights.Count && i < 8 && lights.Data; ++i) {
            UObject* l = lights.Data[i];
            if (!l || !eb.IsLiveObject(l)) { Log(std::string("Probe: shepcopy light: ") + who + " light " + std::to_string(i) + ": none"); continue; }
            const uint8_t* c = &Field<uint8_t>(l, Light_Color);
            UObject* lle = Field<UObject*>(l, Light_LightEnvironment);
            UObject* lo = Field<UObject*>(l, ActorComponent_Owner);
            char b[300];
            snprintf(b, sizeof b, " (%s): scene %s, flags %08x, component flags %08x, brightness %.3f, colour (%u %u %u %u), channels %08x, env %s, owner ",
                     eb.Name(eb.ClassOf(l)), Field<void*>(l, Light_SceneInfo) ? "set" : "NULL", Field<uint32_t>(l, Light_Flags),
                     Field<uint32_t>(l, ActorComponent_Flags), Field<float>(l, Light_Brightness), c[2], c[1], c[0], c[3],
                     Field<uint32_t>(l, Light_LightingChannels), lle == le ? "this" : (lle ? eb.NameWithNumber(lle).c_str() : "none"));
            Log(std::string("Probe: shepcopy light: ") + who + " light " + std::to_string(i) + ": " + eb.NameWithNumber(l) + b +
                (lo ? eb.NameWithNumber(lo) : std::string("none")));
        }
    };
    auto partText = [&](UObject* c) {
        if (!c || !eb.IsLiveObject(c)) return std::string("none");
        char b[160];
        UObject* owner = Field<UObject*>(c, ActorComponent_Owner);
        snprintf(b, sizeof b, ": light flags %08x, component flags %08x, owner ", Field<uint32_t>(c, Primitive_LightFlags), Field<uint32_t>(c, ActorComponent_Flags));
        UObject* le = Field<UObject*>(c, Primitive_LightEnvironment);
        return eb.NameWithNumber(c) + b + (owner ? eb.NameWithNumber(owner) : std::string("none")) + ", light env " + (le ? eb.NameWithNumber(le) : std::string("none"));
    };
    UObject* ourLe = eb.IsA(me, "BioPawn") ? Field<UObject*>(me, BioPawn_LightEnv) : nullptr;
    UObject* itsLe = eb.IsA(copy, "BioPawn") ? Field<UObject*>(copy, BioPawn_LightEnv) : nullptr;
    Log("Probe: shepcopy light: ours " + leText(ourLe));
    Log("Probe: shepcopy light: copy " + leText(itsLe));
    logLights("ours", ourLe);
    logLights("copy", itsLe);
    const auto ours = parts(me), its = parts(copy);
    for (const auto& pr : ours) Log("Probe: shepcopy light: " + pr.first + ": ours " + partText(pr.second));
    for (const auto& pr : its) Log("Probe: shepcopy light: " + pr.first + ": copy " + partText(pr.second));
    {
        const FVector a = eb.Location(copy), b = eb.Location(me);
        char t[200];
        snprintf(t, sizeof t, "copy at (%.0f, %.0f, %.0f), %.0f units from us, hidden %d, yaw %d (ours %d)", a.X, a.Y, a.Z, (a - b).Size(),
                 (Field<uint32_t>(copy, Actor_HiddenFlags) & Actor_bHidden) ? 1 : 0, eb.Rotation(copy).Yaw & 0xFFFF, eb.Rotation(me).Yaw & 0xFFFF);
        Log(std::string("Probe: shepcopy light: ") + t);
    }
    if (opt == "reset") {
        int n = 0;
        std::vector<UObject*> les;
        if (itsLe && eb.IsLiveObject(itsLe)) les.push_back(itsLe);
        for (const auto& pr : its) {
            if (!pr.second || !eb.IsLiveObject(pr.second)) continue;
            UObject* le = Field<UObject*>(pr.second, Primitive_LightEnvironment);
            if (le && eb.IsLiveObject(le) && std::find(les.begin(), les.end(), le) == les.end()) les.push_back(le);
        }
        for (UObject* le : les) {
            Parms::BoolParm off{ 0u }, on{ 1u };
            if (eb.Call(le, "SetEnabled", "LightEnvironmentComponent", &off)) ++n;
            if (eb.Call(le, "SetEnabled", "LightEnvironmentComponent", &on)) ++n;
            Parms::ComponentForceUpdate fu{ 0u };
            if (eb.Call(le, "ForceUpdate", "ActorComponent", &fu)) ++n;
        }
        for (const auto& pr : its) {
            if (!pr.second || !eb.IsLiveObject(pr.second)) continue;
            Parms::ComponentForceUpdate fu{ 0u };
            if (eb.Call(pr.second, "ForceUpdate", "ActorComponent", &fu)) ++n;
        }
        Parms::ForceUpdateComponents fc{ 0u, 0u };
        if (eb.Call(copy, "ForceUpdateComponents", "Actor", &fc)) ++n;
        Log("Probe: shepcopy light reset: " + std::to_string(n) + " calls made on " + std::to_string(les.size()) +
            " light env(s); now copy " + leText(itsLe) + "; take a screenshot, and run shepcopy light again in 2 s");
    } else if (opt == "share") {
        if (!ourLe || !eb.IsLiveObject(ourLe)) { Log("Probe: shepcopy light share: our pawn has no light env"); return; }
        int n = 0;
        for (const auto& pr : its) {
            if (!pr.second || !eb.IsLiveObject(pr.second) || !eb.IsA(pr.second, "PrimitiveComponent")) continue;
            Parms::SetLightEnvironment sl{ ourLe };
            if (eb.Call(pr.second, "SetLightEnvironment", "PrimitiveComponent", &sl)) ++n;
            Log("Probe: shepcopy light share: " + pr.first + ": now " + partText(pr.second));
        }
        Log("Probe: shepcopy light share: " + std::to_string(n) + " parts now lit by our " + eb.NameWithNumber(ourLe) +
            "; take a screenshot (lit = the copy's own light env is the cause)");
    } else if (opt == "rebind") {   // v0.20.41 (000686: share lit it; the copy's own env listed 2 parts, ours 5): each part re-pointed at its own env
        if (!itsLe || !eb.IsLiveObject(itsLe)) { Log("Probe: shepcopy light rebind: the copy has no light env"); return; }
        int n = 0;
        for (const auto& pr : its) {
            if (!pr.second || !eb.IsLiveObject(pr.second) || !eb.IsA(pr.second, "PrimitiveComponent")) continue;
            Parms::SetLightEnvironment none{ nullptr }, own{ itsLe };   // through None: SetLightEnvironment may do nothing for the same env
            if (eb.Call(pr.second, "SetLightEnvironment", "PrimitiveComponent", &none)) ++n;
            if (eb.Call(pr.second, "SetLightEnvironment", "PrimitiveComponent", &own)) ++n;
            Log("Probe: shepcopy light rebind: " + pr.first + ": now " + partText(pr.second));
        }
        Log("Probe: shepcopy light rebind: " + std::to_string(n) + " calls made; the copy's env now " + leText(itsLe) +
            "; take a screenshot, and run shepcopy light again in 2 s (the reattach is deferred)");
    } else if (opt == "reattach" || opt == "recreate" || opt == "full") {
        // v0.20.42 (000691: rebind and reset left it dark): reattach = Actor.ReattachComponent(env) (the env's state and lights made
        // again); recreate = DetachComponent + AttachComponent of the env, then every part re-pointed at it; full = bForceFullUpdate + ForceUpdate
        if (!itsLe || !eb.IsLiveObject(itsLe)) { Log("Probe: shepcopy light " + opt + ": the copy has no light env"); return; }
        int n = 0;
        Parms::ActorComponentParm ac{ itsLe };
        if (opt == "reattach") {
            if (eb.Call(copy, "ReattachComponent", "Actor", &ac)) ++n;
        } else if (opt == "recreate") {
            if (eb.Call(copy, "DetachComponent", "Actor", &ac)) ++n;
            Parms::ActorComponentParm ac2{ itsLe };
            if (eb.Call(copy, "AttachComponent", "Actor", &ac2)) ++n;
            for (const auto& pr : its) {
                if (!pr.second || !eb.IsLiveObject(pr.second) || !eb.IsA(pr.second, "PrimitiveComponent")) continue;
                Parms::SetLightEnvironment none{ nullptr }, own{ itsLe };
                if (eb.Call(pr.second, "SetLightEnvironment", "PrimitiveComponent", &none)) ++n;
                if (eb.Call(pr.second, "SetLightEnvironment", "PrimitiveComponent", &own)) ++n;
            }
        } else {
            Field<uint32_t>(itsLe, LightEnv_Flags) |= LightEnv_bForceFullUpdate;
            Parms::ComponentForceUpdate fu{ 0u };
            if (eb.Call(itsLe, "ForceUpdate", "ActorComponent", &fu)) ++n;
        }
        Log("Probe: shepcopy light " + opt + ": " + std::to_string(n) + " calls made; the copy's env now " + leText(itsLe) +
            "; take a screenshot, and run shepcopy light again in 2 s");
        logLights("copy", itsLe);
    } else if (!opt.empty()) Log("Probe: shepcopy light: unknown option '" + opt + "' (reset|share|rebind|reattach|recreate|full)");
}

void Stage1Probe::ShepCopyTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (eb.WorldEpoch() != m_shepCopyEpoch || !eb.IsLiveObject(m_shepCopy) || eb.IsPendingKill(m_shepCopy)) {
        Log("Probe: shepcopy: the copy is gone (a new world or destroyed)");
        m_shepCopy = nullptr; m_shepFollowUntilMs = 0;
        return;
    }
    if (m_shepFollowUntilMs <= 0) return;
    APawn* me = eb.PlayerPawn();
    if (!me || now >= m_shepFollowUntilMs) { m_shepFollowUntilMs = 0; Log("Probe: shepcopy follow: done"); return; }
    const FVector l = eb.Location(me);
    const FRotator r = eb.Rotation(me);
    const double yaw = r.Yaw * 6.283185307179586 / 65536.0;   // 150 units to our right
    const FVector at{ static_cast<float>(l.X - 150.0 * std::sin(yaw)), static_cast<float>(l.Y + 150.0 * std::cos(yaw)), l.Z };
    const FVector v = eb.Velocity(me);
    const bool ok = eb.ApplyPuppetTransform(m_shepCopy, at, r, v);
    if (now >= m_shepNextLogMs) {
        m_shepNextLogMs = now + 2000.0;
        const FVector cv = eb.Velocity(m_shepCopy);
        char b[200];
        snprintf(b, sizeof b, "our speed %.0f, its velocity %.0f, physics %u, move %s", v.Size(), cv.Size(), Field<uint8_t>(m_shepCopy, Actor_Physics), ok ? "ok" : "REFUSED");
        Log("Probe: shepcopy follow: " + std::string(b));
    }
}

// v0.20.35 (F2): station <tag|name> [leave 1|2]: whether a pawn stands in an action station (BioActorBehavior.m_bInActionStation,
// m_nLeaveActionStation); "leave 1" asks it to exit the game's way, "leave 2" is the combat exit that damage uses.
void Stage1Probe::Station(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    std::istringstream in(args);
    std::string what, verb; int how = 1;
    in >> what >> verb >> how;
    std::string why;
    AActor* a = what.empty() ? nullptr : FindActor(what, &why);
    APawn* p = (a && eb.IsA(a, "BioPawn")) ? static_cast<APawn*>(a) : nullptr;
    if (!p) { Log("Probe: station " + what + ": no BioPawn (" + why + ")"); return; }
    UObject* beh = Field<UObject*>(p, BioPawn_Behavior);
    if (!beh || !eb.IsA(beh, "BioActorBehavior")) { Log("Probe: station " + eb.NameWithNumber(p) + ": no behavior"); return; }
    char b[200];
    snprintf(b, sizeof b, ": in an action station %d, m_nLeaveActionStation %d, behavior flags 0x%X, physics %u", PortGame::InActionStation(p) ? 1 : 0,
             Field<int32_t>(beh, Behavior_LeaveActionStation), Field<uint32_t>(beh, Behavior_Flags274), Field<uint8_t>(p, Actor_Physics));
    Log("Probe: station " + eb.NameWithNumber(p) + b);
    if (Lower(verb) == "leave") {
        if (how < 1 || how > 5) how = 1;
        PortGame::LeaveActionStation(p, how);
        Log("Probe: station " + eb.NameWithNumber(p) + ": m_nLeaveActionStation = " + std::to_string(how) + "; run station " + what + " again in a second");
    }
}

void Stage1Probe::Walk(const std::string& args) {
    std::istringstream in(args);
    std::string first, extra; double speed = 200;
    in >> first;
    if (Lower(first) == "off") { if (m_walkUntilMs > 0) Log("Probe: walk: off"); m_walkUntilMs = 0; return; }
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = eb.PlayerPawn();
    if (!me) { Log("Probe: walk: no player pawn"); return; }
    m_walkTarget = nullptr;
    m_walkFrom = eb.Location(me);
    if (Lower(first) == "to") {
        // v0.20.38 (ME1 QA, 000669: straight walks met the lockers): walk to <tag|name|path|hub:<filter>> [speed] [s], steered at the
        // target every tick until within 120 units
        std::string what, how; double sp = 200, secs = 60;
        in >> what >> sp >> secs;
        const bool hub = Lower(what).rfind("hub:", 0) == 0;
        AActor* t = what.empty() ? nullptr : hub ? PortKismet::Get().HubGotoTarget(what.substr(4), &how) : FindActor(what, &how);
        if (!t) { Log("Probe: walk to <tag|name|path|hub:<filter>> [speed] [s]: nothing called '" + what + "' here"); return; }
        m_walkTarget = t;
        m_walkTargetEpoch = eb.WorldEpoch();
        m_walkDir = 1;
        m_walkSpeed = std::max(20.0, std::min(sp > 0 ? sp : 200.0, 900.0));
        const double now = EngineBridge::NowMs();
        m_walkUntilMs = now + std::max(1.0, std::min(secs > 0 ? secs : 60.0, 120.0)) * 1000.0;
        m_walkLastMs = now;
        m_walkNextLogMs = 0;
        FVector d = eb.Location(t) - m_walkFrom; d.Z = 0;
        char b[120];
        snprintf(b, sizeof b, ", %.0f units away, at %.0f units/s", d.Size(), m_walkSpeed);
        Log("Probe: walk to " + how + b);
        return;
    }
    double s = std::atof(first.c_str());
    if (s <= 0) s = 5;
    s = std::min(s, 60.0);
    m_walkDir = 1;
    while (in >> extra) { if (Lower(extra) == "back") m_walkDir = -1; else if (std::atof(extra.c_str()) > 0) speed = std::atof(extra.c_str()); }
    m_walkSpeed = std::max(20.0, std::min(speed, 900.0));
    const double now = EngineBridge::NowMs();
    m_walkUntilMs = now + s * 1000.0;
    m_walkLastMs = now;
    m_walkNextLogMs = 0;
    Log("Probe: walk " + std::to_string(static_cast<int>(s)) + " s at " + std::to_string(static_cast<int>(m_walkSpeed)) + " units/s" +
        (m_walkDir < 0 ? " backwards" : ""));
}

namespace MakoSplit {   // v0.20.107 (EngineBridgeGame.cpp's detour)
extern std::atomic<UObject*> g_pc;
extern FRotator g_host, g_gunner;
extern bool g_camOnly;   // v0.20.108
extern std::atomic<int> g_vpFrames;   // v0.20.109
extern std::atomic<uint32_t> g_vpName;
extern int g_vpFrame, g_vpCalls;
extern std::atomic<UObject*> g_viewPc;   // v0.20.110
extern FVector g_vehLoc;
extern int g_viewTurret, g_viewCannon, g_viewOther;
extern std::atomic<uint32_t> g_adjAimName;   // v0.20.111
extern UObject* g_weapons[4];
extern FVector g_aimPoint;
extern int g_viewShots;
}

// v0.20.107: the split ends with the host's own rotation back on the controller (pc null: a new world, nothing written)
void Stage1Probe::MakoSplitOff(UObject* pc) {
    UObject* was = MakoSplit::g_pc.exchange(nullptr);
    if (was && pc == was) Field<FRotator>(pc, Actor_Rotation) = MakoSplit::g_host;
    if (was || m_makoSplit) Log(std::string("Probe: mako split: off") + (was && pc == was ? " (the host's own rotation back)" : ""));
    m_makoSplit = false;
    if (MakoSplit::g_viewPc.exchange(nullptr) || m_makoView)   // v0.20.110
        Log("Probe: mako view: off (turret reads given the gunner's view " + std::to_string(MakoSplit::g_viewTurret) + ", cannon reads " +
            std::to_string(MakoSplit::g_viewCannon) + ", other reads left as the host's " + std::to_string(MakoSplit::g_viewOther) +
            ", shots aimed at the gunner's point " + std::to_string(MakoSplit::g_viewShots) + ")");
    m_makoView = false;
}

// v0.20.105 (D2): the vehicle our controller drives (or sits in) and its behavior
AActor* Stage1Probe::MakoVehicle(UObject** behavior) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = eb.PlayerPawn();
    if (behavior) *behavior = nullptr;
    if (!me || !eb.IsLiveObject(me) || !eb.IsA(me, "BioVehicleBase")) return nullptr;
    UObject* beh = Field<UObject*>(me, Vehicle_Behavior);
    if (behavior) *behavior = (beh && eb.IsLiveObject(beh)) ? beh : nullptr;
    return me;
}

void Stage1Probe::Mako(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    std::istringstream in(args);
    std::string what;
    in >> what;
    what = Lower(what);
    if (what == "enter") {   // mako enter [name]: our controller gets in (BioPlayerController.BioEnterVehicle, native)
        std::string name = "BioVehicleWheeled_0", how;
        in >> name;
        AActor* v = FindActor(name, &how);
        if (!v || !eb.IsA(v, "BioVehicleBase")) { Log("Probe: mako enter [name]: no vehicle called '" + name + "' here"); return; }
        UObject* pc = eb.PC();
        Parms::EnterVehicle p{ v, 0 };
        const bool ok = pc && eb.Call(pc, "BioEnterVehicle", "BioPlayerController", &p);
        Log("Probe: mako enter " + how + ": " + (ok ? (p.ReturnValue ? "in" : "refused (false)") : "NOT called"));
        return;
    }
    if (what == "seat") {   // v0.20.113 (D2): mako seat [info|toggle|look <yaw deg> [pitch deg]] (MakoGunnerLE1)
        std::string rest;
        std::getline(in, rest);
        while (!rest.empty() && rest.front() == ' ') rest.erase(rest.begin());
        MakoGunnerLE1::Probe(rest);
        return;
    }
    UObject* beh = nullptr;
    AActor* veh = MakoVehicle(&beh);
    if (!veh || !beh) {
        APawn* me = eb.PlayerPawn();
        Log("Probe: mako: our pawn " + std::string(me ? eb.NameWithNumber(me) + " (" + eb.Name(eb.ClassOf(me)) + ")" : "none") + " is no vehicle with a behavior");
        return;
    }
    auto& infos = Field<TArray<uint8_t>>(beh, VehBehavior_WeaponInfo);
    if (what.empty() || what == "info") {
        UObject* pc = eb.PC();
        char head[200];
        const FRotator r = eb.Rotation(veh);
        snprintf(head, sizeof head, "Probe: mako: %s (%s), behavior %s, zoom turret %d, flags 0x%X, yaw %d; bFire %d, bFireCannon %d, camera-relative steering %d; %d weapon(s):",
                 eb.NameWithNumber(veh).c_str(), eb.Name(eb.ClassOf(veh)), eb.NameWithNumber(beh).c_str(),
                 Field<int32_t>(beh, VehBehavior_CurrentZoomTurret), Field<uint32_t>(beh, VehBehavior_Flags), r.Yaw,
                 pc ? Field<uint8_t>(pc, Controller_bFire) : -1, pc ? Field<uint8_t>(pc, BioPC_FireCannon) : -1,
                 pc ? ((Field<uint32_t>(pc, BioPC_Flags0BB0) & BioPC_bCameraRelativeVehicleSteering) ? 1 : 0) : -1, infos.Count);
        std::string line = head;
        for (int i = 0; infos.Data && i < std::min(infos.Count, 8); ++i) {
            const uint8_t* w = infos.Data + static_cast<size_t>(i) * VehWeaponInfo_Stride;
            UObject* wp = *reinterpret_cast<UObject* const*>(w + VehWeaponInfo_Weapon);
            char b[160];
            snprintf(b, sizeof b, " [%d] %s turret %d, cone yaw %.0f / pitch %.0f deg;", i,
                     wp && eb.IsLiveObject(wp) ? (eb.NameWithNumber(wp) + " (" + eb.Name(eb.ClassOf(wp)) + ")").c_str() : "none",
                     *reinterpret_cast<const int32_t*>(w + VehWeaponInfo_TurretIndex), *reinterpret_cast<const float*>(w + VehWeaponInfo_YawHalfDeg),
                     *reinterpret_cast<const float*>(w + VehWeaponInfo_PitchHalfDeg));
            line += b;
        }
        Log(line);
        return;
    }
    const double now = EngineBridge::NowMs();
    if (what == "aim") {
        std::string a;
        in >> a;
        if (Lower(a) == "off") { m_makoAimUntilMs = 0; m_makoAimActor = nullptr; MakoSplitOff(eb.PC()); Log("Probe: mako aim: off"); return; }
        double secs = 10;
        m_makoAimActor = nullptr;
        std::string how;
        if (Lower(a) == "ahead") {   // a point <dist> units out, <yaw deg> to the right of the vehicle's heading
            double dist = 3000, yawDeg = 0;
            in >> dist >> yawDeg >> secs;
            const FRotator r = eb.Rotation(veh);
            const double yaw = r.Yaw * (3.14159265358979 / 32768.0) + yawDeg * (3.14159265358979 / 180.0);
            const FVector at = eb.Location(veh);
            m_makoAim = FVector(at.X + static_cast<float>(std::cos(yaw) * dist), at.Y + static_cast<float>(std::sin(yaw) * dist), at.Z);
            char b[96];
            snprintf(b, sizeof b, "%.0f units ahead, %.0f deg right of the heading", dist, yawDeg);
            how = b;
        } else if (!a.empty() && (std::isdigit(static_cast<unsigned char>(a[0])) || a[0] == '-')) {
            double y = 0, z = 0;
            in >> y >> z >> secs;
            m_makoAim = FVector(static_cast<float>(std::atof(a.c_str())), static_cast<float>(y), static_cast<float>(z));
            how = "a fixed point";
        } else {
            AActor* t = a.empty() ? nullptr : FindActor(a, &how);
            if (!t) { Log("Probe: mako aim <x y z>|ahead <dist> [yaw deg]|<tag|name> [s] [turret] | off: nothing called '" + a + "' here"); return; }
            m_makoAimActor = t;
            m_makoAim = eb.Location(t);
            in >> secs;
        }
        int turret = -1;
        m_makoCtl = false;
        MakoSplitOff(eb.PC());
        for (std::string tok; in >> tok;) {   // [turret] [ctl|split]
            if (Lower(tok) == "ctl") m_makoCtl = true;
            else if (Lower(tok) == "split" || Lower(tok) == "splitcam") { m_makoSplit = true; MakoSplit::g_camOnly = Lower(tok) == "splitcam"; }
            else if (Lower(tok) == "view") m_makoView = true;   // v0.20.110
            else if (!tok.empty() && std::isdigit(static_cast<unsigned char>(tok[0]))) turret = std::atoi(tok.c_str());
        }
        m_makoTurret = turret;
        if (m_makoView) {   // v0.20.110
            if (MakoSplit::g_vpName.load() == 0xFFFFFFFFu) {
                FNameRaw n{};
                if (eb.FindName("GetPlayerViewPoint", n)) MakoSplit::g_vpName.store(n.Index);
            }
            if (MakoSplit::g_vpName.load() == 0xFFFFFFFFu) { m_makoView = false; Log("Probe: mako aim view: the name GetPlayerViewPoint isn't in the pools"); return; }
            if (MakoSplit::g_adjAimName.load() == 0xFFFFFFFFu) {   // v0.20.111
                FNameRaw n{};
                if (eb.FindName("GetAdjustedAim", n)) MakoSplit::g_adjAimName.store(n.Index);
                else Log("Probe: mako aim view: the name GetAdjustedAim isn't in the pools (the shots keep their own aim)");
            }
            MakoSplit::g_viewTurret = MakoSplit::g_viewCannon = MakoSplit::g_viewOther = MakoSplit::g_viewShots = 0;
            how += "; view: the turret's and the cannon's GetPlayerViewPoint reads get the gunner's view, the rest stay the host's";
        }
        if (m_makoCtl) how += "; ctl: our controller's rotation turned at it every tick";
        if (m_makoSplit) how += MakoSplit::g_camOnly ? "; splitcam: the gunner's rotation everywhere but UpdateCamera (ours there; the mouse's turns go to ours)"
                                                     : "; split: the gunner's rotation outside PlayerTick and UpdateCamera, ours in them";
        m_makoAimUntilMs = now + std::max(1.0, std::min(secs > 0 ? secs : 10.0, 120.0)) * 1000.0;
        m_makoAimLogMs = 0;
        m_makoEpoch = eb.WorldEpoch();
        char b[160];
        snprintf(b, sizeof b, " at (%.0f, %.0f, %.0f) for %.0f s, turret %s", m_makoAim.X, m_makoAim.Y, m_makoAim.Z, (m_makoAimUntilMs - now) / 1000.0,
                 turret < 0 ? "all" : std::to_string(turret).c_str());
        Log("Probe: mako aim: " + how + b + " (set every tick)");
        return;
    }
    if (what == "tp") {   // v0.20.112 (D2-9): mako tp <tag|name>|<x y z> [dist]: our Mako `dist` units short of it, facing it
        std::string a, how;
        in >> a;
        FVector target;
        if (!a.empty() && (std::isdigit(static_cast<unsigned char>(a[0])) || a[0] == '-')) {
            double y = 0, z = 0;
            in >> y >> z;
            target = FVector(static_cast<float>(std::atof(a.c_str())), static_cast<float>(y), static_cast<float>(z));
            how = "a fixed point";
        } else {
            AActor* t = a.empty() ? nullptr : FindActor(a, &how);
            if (!t) { Log("Probe: mako tp <tag|name>|<x y z> [dist]: nothing called '" + a + "' here"); return; }
            target = eb.Location(t);
        }
        double dist = 3000;
        in >> dist;
        dist = std::max(0.0, std::min(dist, 60000.0));
        const FVector from = eb.Location(veh);
        const double dx = target.X - from.X, dy = target.Y - from.Y, flat = std::sqrt(dx * dx + dy * dy);
        const double ux = flat > 1.0 ? dx / flat : 1.0, uy = flat > 1.0 ? dy / flat : 0.0;
        const FVector to(target.X - static_cast<float>(ux * dist), target.Y - static_cast<float>(uy * dist), target.Z + 400.0f);
        // the vehicle only: its riders (hidden, based on it) go with it
        Parms::SetLocation loc{ { to.X, to.Y, to.Z }, 0 };
        const bool moved = eb.Call(veh, "SetLocation", "Actor", &loc) && loc.ReturnValue;
        FRotator r = eb.Rotation(veh);
        r.Yaw = static_cast<int32_t>(std::atan2(uy, ux) * (32768.0 / 3.14159265358979)) & 0xFFFF;
        r.Pitch = r.Roll = 0;
        Parms::SetRotation rot{ { r.Pitch, r.Yaw, r.Roll }, 0 };
        eb.Call(veh, "SetRotation", "Actor", &rot);
        Parms::VehicleOnTeleport tp{ nullptr, nullptr };   // the rigid body to the new spot, rotation set, momentum killed
        const bool synced = eb.Call(veh, "OnTeleport", "BioVehicleBase", &tp);
        const FVector at = eb.Location(veh);
        char b[260];
        snprintf(b, sizeof b, "Probe: mako tp %s (%.0f, %.0f, %.0f), %.0f units short: SetLocation %s, OnTeleport %s; now at (%.0f, %.0f, %.0f) yaw %d (was %.0f units away)",
                 how.c_str(), target.X, target.Y, target.Z, dist, moved ? "ok" : "REFUSED", synced ? "called" : "NOT called", at.X, at.Y, at.Z, r.Yaw, flat);
        Log(b);
        return;
    }
    if (what == "vpwatch") {   // v0.20.109: mako vpwatch [frames]: every GetPlayerViewPoint call and its native callers
        int frames = 3;
        in >> frames;
        frames = std::max(1, std::min(frames, 10));
        if (MakoSplit::g_vpName.load() == 0xFFFFFFFFu) {
            FNameRaw n{};
            if (eb.FindName("GetPlayerViewPoint", n)) MakoSplit::g_vpName.store(n.Index);
        }
        if (MakoSplit::g_vpName.load() == 0xFFFFFFFFu) { Log("Probe: mako vpwatch: the name GetPlayerViewPoint isn't in the pools"); return; }
        MakoSplit::g_vpFrame = 0;
        MakoSplit::g_vpCalls = 0;
        MakoSplit::g_vpFrames.store(frames);
        Log("Probe: mako vpwatch: watching " + std::to_string(frames) + " frame(s)" + (m_makoSplit ? " (during a split)" : m_makoCtl ? " (during a ctl aim)" : ""));
        return;
    }
    if (what == "steer") {   // v0.20.106: mako steer camera|vehicle: BioPlayerController.bUseCameraRelativeVehicleSteering
        std::string how;
        in >> how;
        UObject* pc = eb.PC();
        if (!pc) return;
        uint32_t& f = Field<uint32_t>(pc, BioPC_Flags0BB0);
        if (Lower(how) == "camera") f |= BioPC_bCameraRelativeVehicleSteering;
        else if (Lower(how) == "vehicle") f &= ~BioPC_bCameraRelativeVehicleSteering;
        Log(std::string("Probe: mako steer: camera-relative steering ") + ((f & BioPC_bCameraRelativeVehicleSteering) ? "on" : "off"));
        return;
    }
    // v0.21.34 (G6, DECISIONS: a co-op player may stay on foot while the host drives; QA's Q1-Q4 before any code):
    //   mako squad                   the driver's squad: each member's hidden/attach/collision/base/physics and distance
    //   mako out <tag|name> [dist]   that squad member out of the Mako: unhidden, not hard-attached, no base, collision on, walking,
    //                                beside the Mako (dist units to its right, default 400)
    //   mako squadenter              BioVehicleBehaviorBase.SquadEnter(the driver's squad) again (Q4)
    //   mako kill <tag|name>         lethal TakeDamage on that pawn, instigated by the Mako (Q3; needs invulnerability off)
    if (what == "squad" || what == "out" || what == "squadenter" || what == "kill") {
        UObject* beh = nullptr;
        AActor* veh = MakoVehicle(&beh);
        APawn* drv = veh ? Field<APawn*>(veh, Vehicle_Driver) : nullptr;
        UObject* pb = drv && eb.IsLiveObject(drv) && eb.IsA(drv, "BioPawn") ? Field<UObject*>(drv, BioPawn_Behavior) : nullptr;
        UObject* squad = pb && eb.IsLiveObject(pb) ? Field<UObject*>(pb, EpicBehavior_Squad) : nullptr;
        if (!veh || !beh || !squad || !eb.IsLiveObject(squad)) { Log("Probe: mako " + what + ": we drive no Mako with a squad here"); return; }
        if (what == "kill") {
            std::string a, how; in >> a;
            AActor* t = a.empty() ? nullptr : FindActor(a, &how);
            if (!t || !eb.IsA(t, "BioPawn") || t == drv) { Log("Probe: mako kill <tag|name>: no pawn called '" + a + "'"); return; }
            APawn* tp = static_cast<APawn*>(t);
            const float hp = eb.GetHealth(tp), sh = eb.GetShields(tp);
            const bool ok = eb.ApplyDamage(tp, std::max(hp, 0.0f) + std::max(sh, 0.0f) + 1000.0f, static_cast<APawn*>(veh), nullptr);   // nullptr: as cooptest hostkill
            char line[220];
            std::snprintf(line, sizeof line, "Probe: mako kill: %s (%s; %.0f health, %.0f shields): TakeDamage %s, now %s", eb.NameWithNumber(tp).c_str(), how.c_str(),
                          hp, sh, ok ? "ok" : "FAILED", eb.IsDownOrDead(tp) ? "dead" : "still alive");
            Log(line);
            return;
        }
        if (what == "squadenter") {
            Parms::SquadEnter se{ squad };
            const bool ok = eb.Call(beh, "SquadEnter", "BioVehicleBehaviorBase", &se);
            Log(std::string("Probe: mako squadenter: SquadEnter(") + eb.NameWithNumber(squad) + ") " + (ok ? "called" : "FAILED"));
            return;
        }
        if (what == "out") {
            std::string a; in >> a;
            double dist = 400; in >> dist;
            std::string how;
            AActor* t = a.empty() ? nullptr : FindActor(a, &how);
            if (!t || !eb.IsA(t, "BioPawn") || t == drv) { Log("Probe: mako out <tag|name> [dist]: no squad pawn called '" + a + "'"); return; }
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
            Parms::SetLocation sl{ { at.X - static_cast<float>(std::sin(yaw) * dist), at.Y + static_cast<float>(std::cos(yaw) * dist), at.Z + 100.0f }, 0 };
            eb.Call(t, "SetLocation", "Actor", &sl);
            Field<FVector>(t, Actor_Velocity) = FVector(0, 0, 0);
            Parms::SetPhysics ph{ Physics_Walking, {} };
            eb.Call(t, "SetPhysics", "Actor", &ph);
            Log("Probe: mako out: " + eb.NameWithNumber(t) + " (" + how + ") out of the Mako" + (sl.ReturnValue ? "" : " (SetLocation refused)"));
        }
        auto& members = Field<TArray<uint8_t>>(squad, BioBaseSquad_Members);
        const int count = (members.Data && members.Count > 0 && members.Count <= 16) ? members.Count : 0;
        Log("Probe: mako squad: " + eb.NameWithNumber(squad) + " of driver " + eb.NameWithNumber(drv) + ": " + std::to_string(count) + " members");
        for (int i = 0; i < count; ++i) {
            APawn* m = Field<APawn*>(members.Data + static_cast<size_t>(i) * MemberData_Stride, MemberData_SquadMember);
            if (!m || !eb.IsLiveObject(m)) continue;
            const uint32_t col = Field<uint32_t>(m, Actor_CollideFlags);
            AActor* base = Field<AActor*>(m, Actor_Base);
            const FVector mv = eb.Location(m), vv = eb.Location(veh);
            const double dx = mv.X - vv.X, dy = mv.Y - vv.Y, dz = mv.Z - vv.Z;
            char dist[48];
            std::snprintf(dist, sizeof dist, ", %.0f from the Mako", std::sqrt(dx * dx + dy * dy + dz * dz));
            Log("Probe: mako squad: [" + std::to_string(i) + "] " + eb.NameWithNumber(m) + ": hidden " + ((Field<uint32_t>(m, Actor_HiddenFlags) & Actor_bHidden) ? "yes" : "no") +
                ", collide world " + ((col & Actor_bCollideWorld) ? "on" : "off") + ", physics " + std::to_string(Field<uint8_t>(m, Actor_Physics)) +
                ", base " + (base ? eb.NameWithNumber(base) : std::string("none")) + dist);
        }
        return;
    }
    if (what == "god") {   // v0.21.38 (me1-qa 001483/001485: X57's turrets killed the Mako): mako god on|off, our Mako's health kept full
        std::string v; in >> v;
        UObject* beh = nullptr;
        AActor* veh = MakoVehicle(&beh);
        m_makoGod = Lower(v) != "off";
        if (veh) {
            if (m_makoGod) Field<uint32_t>(veh, Actor_CollideFlags) &= ~Actor_bCanBeDamaged;
            else Field<uint32_t>(veh, Actor_CollideFlags) |= Actor_bCanBeDamaged;
        }
        Log(std::string("Probe: mako god ") + (m_makoGod ? "on" : "off") + (veh ? " (" + eb.NameWithNumber(veh) + ": bCanBeDamaged " + (m_makoGod ? "off" : "on") + ", health refilled each tick)" : " (we drive no Mako now; it applies when we do)"));
        return;
    }
    if (what == "fire") {
        std::string kind;
        double secs = 2;
        in >> kind >> secs;
        m_makoCannon = Lower(kind) != "gun";
        m_makoFireUntilMs = now + std::max(0.1, std::min(secs > 0 ? secs : 2.0, 30.0)) * 1000.0;
        m_makoEpoch = eb.WorldEpoch();
        Log(std::string("Probe: mako fire: ") + (m_makoCannon ? "cannon (bFireCannon)" : "machine gun (bFire)") + " for " +
            std::to_string(static_cast<int>(secs * 1000)) + " ms");
        return;
    }
    Log("Probe: mako enter [name] | info | seat [info|toggle|mute <s>|look <yaw> [pitch]] | tp <tag|name>|<x y z> [dist] | aim <x y z>|ahead <dist> [yaw deg]|<tag|name> [s] [turret] [ctl] | aim off | steer camera|vehicle | fire cannon|gun [s]");
}

void Stage1Probe::MakoTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* beh = nullptr;
    AActor* veh = MakoVehicle(&beh);
    UObject* pc = eb.PC();
    if (m_makoGod && veh && beh && eb.IsA(beh, "BioEpicPawnBehavior")) {   // v0.21.38: mako god
        Field<uint32_t>(veh, Actor_CollideFlags) &= ~Actor_bCanBeDamaged;
        Parms::FloatReturn mx{ -1.0f };
        if (eb.Call(beh, "GetMaxHealth", "BioEpicPawnBehavior", &mx) && mx.ReturnValue > 0.0f) {
            Parms::FloatParm v{ mx.ReturnValue };
            eb.Call(beh, "SetCurrentHealth", "BioEpicPawnBehavior", &v);
        }
    }
    // v0.21.42 (me1-qa 001515: with only `mako god` on, m_makoEpoch never matched, so this "stopped" path ran every tick and switched
    // the gunner seat's view hook off 60 times a second): god alone stops here
    if (m_makoAimUntilMs <= 0 && m_makoFireUntilMs <= 0) return;
    if (!veh || !beh || !pc || eb.WorldEpoch() != m_makoEpoch) {
        if (m_makoFireUntilMs > 0 && pc) { Field<uint8_t>(pc, BioPC_FireCannon) = 0; Field<uint8_t>(pc, Controller_bFire) = 0; }
        m_makoAimUntilMs = m_makoFireUntilMs = 0;
        m_makoAimActor = nullptr;
        MakoSplitOff(pc && eb.WorldEpoch() == m_makoEpoch ? pc : nullptr);
        Log("Probe: mako: stopped (no vehicle of ours now)");
        return;
    }
    if (m_makoFireUntilMs > 0) {
        const bool on = now < m_makoFireUntilMs;
        Field<uint8_t>(pc, m_makoCannon ? BioPC_FireCannon : Controller_bFire) = on ? 1 : 0;
        if (!on) { m_makoFireUntilMs = 0; Log(std::string("Probe: mako fire: done (") + (m_makoCannon ? "cannon" : "machine gun") + ")"); }
    }
    if (m_makoAimUntilMs <= 0) return;
    if (now >= m_makoAimUntilMs) { m_makoAimUntilMs = 0; m_makoAimActor = nullptr; MakoSplitOff(pc); Log("Probe: mako aim: done"); return; }
    if (m_makoAimActor) {
        if (eb.IsLiveObject(m_makoAimActor) && !eb.IsPendingKill(m_makoAimActor)) m_makoAim = eb.Location(m_makoAimActor);
        else m_makoAimActor = nullptr;
    }
    if (m_makoCtl || m_makoSplit || m_makoView) {   // v0.20.106: the controller's rotation (what the native turret aim reads, 001083) turned at the aim point
        const FVector at = eb.Location(veh);
        const double dx = m_makoAim.X - at.X, dy = m_makoAim.Y - at.Y, dz = m_makoAim.Z - at.Z;
        FRotator g = Field<FRotator>(pc, Actor_Rotation);
        g.Yaw = static_cast<int32_t>(std::atan2(dy, dx) * (32768.0 / 3.14159265358979)) & 0xFFFF;
        g.Pitch = static_cast<int32_t>(std::atan2(dz, std::sqrt(dx * dx + dy * dy)) * (32768.0 / 3.14159265358979)) & 0xFFFF;
        if (m_makoView) {   // v0.20.110: nothing written to the controller; the detour gives the turret's reads this view
            g.Roll = 0;
            MakoSplit::g_gunner = g;
            MakoSplit::g_vehLoc = at;
            MakoSplit::g_aimPoint = m_makoAim;   // v0.20.111: the shots' aim
            auto& wi = Field<TArray<uint8_t>>(beh, VehBehavior_WeaponInfo);
            for (int k = 0; k < 4; ++k)
                MakoSplit::g_weapons[k] = (wi.Data && k < wi.Count) ? *reinterpret_cast<UObject* const*>(wi.Data + static_cast<size_t>(k) * VehWeaponInfo_Stride + VehWeaponInfo_Weapon) : nullptr;
            MakoSplit::g_viewPc.store(pc);
        } else if (m_makoSplit) {   // v0.20.107: the detour swaps it in outside PlayerTick and UpdateCamera
            g.Roll = MakoSplit::g_host.Roll;
            MakoSplit::g_gunner = g;
            if (!MakoSplit::g_pc.load()) { MakoSplit::g_host = Field<FRotator>(pc, Actor_Rotation); MakoSplit::g_pc.store(pc); }
        } else {
            Field<FRotator>(pc, Actor_Rotation) = g;
        }
    }
    auto& infos = Field<TArray<uint8_t>>(beh, VehBehavior_WeaponInfo);
    std::string line;
    for (int i = 0; infos.Data && i < std::min(infos.Count, 8); ++i) {
        const int32_t turret = *reinterpret_cast<const int32_t*>(infos.Data + static_cast<size_t>(i) * VehWeaponInfo_Stride + VehWeaponInfo_TurretIndex);
        if (m_makoTurret >= 0 && turret != m_makoTurret) continue;
        Parms::TurretAimPoint p{};
        p.nTurretIndex = turret;
        p.vTargetLocation = { m_makoAim.X, m_makoAim.Y, m_makoAim.Z };
        const bool ok = eb.Call(beh, "SetDesiredTurretAimPoint", "BioVehicleBehaviorBase", &p);
        char b[96];
        snprintf(b, sizeof b, " turret %d %s rot (%d, %d)", turret, ok ? "->" : "NOT called", p.ReturnValue.Pitch, p.ReturnValue.Yaw);
        line += b;
    }
    if (now - m_makoAimLogMs >= 1000.0) {
        m_makoAimLogMs = now;
        const FRotator cam = eb.Rotation(static_cast<AActor*>(pc));
        char b[160];
        if (m_makoSplit)
            snprintf(b, sizeof b, "; vehicle yaw %d, our controller (%d, %d), split: the host's own (%d, %d)", eb.Rotation(veh).Yaw, cam.Pitch, cam.Yaw,
                     MakoSplit::g_host.Pitch, MakoSplit::g_host.Yaw);
        else
            snprintf(b, sizeof b, "; vehicle yaw %d, our controller (%d, %d)", eb.Rotation(veh).Yaw, cam.Pitch, cam.Yaw);
        std::string view;
        if (m_makoView)
            view = "; view reads so far: turret " + std::to_string(MakoSplit::g_viewTurret) + ", cannon " + std::to_string(MakoSplit::g_viewCannon) +
                   ", other " + std::to_string(MakoSplit::g_viewOther) + "; shots aimed " + std::to_string(MakoSplit::g_viewShots);
        Log("Probe: mako aim:" + (line.empty() ? std::string(" no turret matched") : line) + b + view);
    }
}

void Stage1Probe::AnimWatch(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    std::istringstream in(args);
    std::string what; double secs = 0;
    in >> what >> secs;
    if (Lower(what) == "off") { if (m_animUntilMs > 0) Log("Probe: animwatch: off"); m_animUntilMs = 0; m_animPawn = nullptr; return; }
    APawn* p = FindPawn(what);
    if (!p) { Log("Probe: animwatch <tag|name|squad name|off> [s]: no pawn called '" + what + "' here"); return; }
    const double now = EngineBridge::NowMs();
    m_animPawn = p;
    m_animEpoch = eb.WorldEpoch();
    m_animUntilMs = now + std::max(1.0, std::min(secs > 0 ? secs : 30.0, 180.0)) * 1000.0;
    m_animNextMs = now;
    m_animLastMs = now;
    m_animLast = eb.Location(p);
    UObject* mesh = Field<UObject*>(p, Pawn_Mesh);
    UObject* root = (mesh && eb.IsLiveObject(mesh) && eb.IsA(mesh, "SkeletalMeshComponent")) ? Field<UObject*>(mesh, SkelMeshComp_Animations) : nullptr;
    Log("Probe: animwatch " + eb.NameWithNumber(p) + " (" + eb.Name(eb.ClassOf(p)) + ", tag " + eb.FNameToString(eb.TagOf(p)) + ", controller " +
        (eb.ControllerOf(p) ? std::string(eb.Name(eb.ClassOf(eb.ControllerOf(p)))) : std::string("none")) + ", anim tree " +
        (root && eb.IsLiveObject(root) ? eb.NameWithNumber(root) + " (" + eb.Name(eb.ClassOf(root)) + ")" : std::string("none")) + ") for " +
        std::to_string(static_cast<int>((m_animUntilMs - now) / 1000.0)) + " s");
}

void Stage1Probe::AnimWatchTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* p = m_animPawn;
    if (now >= m_animUntilMs || !p || eb.WorldEpoch() != m_animEpoch || !eb.IsLiveObject(p) || eb.IsPendingKill(p)) {
        Log(std::string("Probe: animwatch: ") + (now >= m_animUntilMs ? "done" : "stopped (the pawn is gone)"));
        m_animUntilMs = 0; m_animPawn = nullptr; return;
    }
    if (now < m_animNextMs) return;
    m_animNextMs = now + 500.0;
    const FVector l = eb.Location(p);
    const double dt = std::max(0.001, (now - m_animLastMs) / 1000.0);
    FVector d = l - m_animLast; d.Z = 0;
    const double moved = d.Size() / dt;
    m_animLast = l; m_animLastMs = now;
    FVector v = Field<FVector>(p, Actor_Velocity), a = Field<FVector>(p, Actor_Acceleration);
    UObject* beh = eb.IsA(p, "BioPawn") ? Field<UObject*>(p, BioPawn_Behavior) : nullptr;
    const float snap = (beh && eb.IsA(beh, "BioPawnBehavior")) ? Field<float>(beh, PawnBehavior_AnimMoveSpeedSnapshot) : -1.f;
    char b[520];
    // v0.20.99 (problem 7, QA 001046): the behavior's start snapshot and desired max speed (fractions), GroundSpeed and the
    // controller, to compare a body we move with a pawn the game walks
    const bool pb = beh && eb.IsA(beh, "BioPawnBehavior");
    AController* ctl = eb.ControllerOf(p);
    snprintf(b, sizeof b, ": at (%.0f, %.0f, %.0f), moved %.0f u/s, velocity %.0f, acceleration %.0f, physics %u, station %d, anim speed %.0f, hidden %d, "
             "start snapshot %.2f, desired max speed %.2f, ground speed %.0f, controller %s, "
             "action state %d, move start %.2f, move stop %.2f",
             l.X, l.Y, l.Z, moved, v.Size(), a.Size(), Field<uint8_t>(p, Actor_Physics), PortGame::InActionStation(p) ? 1 : 0, snap,
             (Field<uint32_t>(p, Actor_HiddenFlags) & Actor_bHidden) ? 1 : 0,
             pb ? Field<float>(beh, PawnBehavior_StartSpeedSnapshot) : -1.f, pb ? Field<float>(beh, PawnBehavior_DesiredMaxSpeed) : -1.f,
             Field<float>(p, Pawn_GroundSpeed), ctl ? eb.Name(eb.ClassOf(ctl)) : "none", (beh && eb.IsA(beh, "BioPawnBehavior")) ? Field<uint8_t>(beh, EpicBehavior_CurrentActionState) : -1,
             (beh && eb.IsA(beh, "BioPawnBehavior")) ? Field<float>(beh, PawnBehavior_MoveStartElapsed) : -1.f,
             (beh && eb.IsA(beh, "BioPawnBehavior")) ? Field<float>(beh, PawnBehavior_MoveStopElapsed) : -1.f);
    std::string seqs, lists;
    int nSeq = 0, nList = 0, visited = 0;
    UObject* mesh = Field<UObject*>(p, Pawn_Mesh);
    UObject* root = (mesh && eb.IsLiveObject(mesh) && eb.IsA(mesh, "SkeletalMeshComponent")) ? Field<UObject*>(mesh, SkelMeshComp_Animations) : nullptr;
    std::vector<std::pair<UObject*, int>> stack;
    std::vector<UObject*> seen;
    if (root && eb.IsLiveObject(root)) stack.push_back({ root, 0 });
    while (!stack.empty() && visited < 600) {
        auto [n, depth] = stack.back(); stack.pop_back();
        if (!n || std::find(seen.begin(), seen.end(), n) != seen.end() || !eb.IsLiveObject(n)) continue;
        seen.push_back(n); ++visited;
        const float w = Field<float>(n, AnimNode_TotalWeight);
        if (w < 0.05f) continue;   // nothing under it shows
        if (eb.IsA(n, "AnimNodeSequence")) {
            if (nSeq < 8) {
                char t[160];
                snprintf(t, sizeof t, " w%.2f r%.2f t%.2f%s", w, Field<float>(n, AnimSeq_Rate), Field<float>(n, AnimSeq_CurrentTime),
                         (Field<uint32_t>(n, AnimSeq_Flags) & 1) ? "" : " stopped");
                seqs += std::string(nSeq ? "; " : "") + eb.FNameToString(Field<FNameRaw>(n, AnimSeq_Name)) + t;
            }
            ++nSeq;
            continue;
        }
        if (!eb.IsA(n, "AnimNodeBlendBase") || depth > 32) continue;
        const auto& ch = Field<TArray<uint8_t>>(n, AnimBlend_Children);
        // v0.20.47 (000706): the native Bio nodes that choose walking: a speed blend's speed, a state blend's active child
        const bool bioSpeed = eb.IsA(n, "BioAnimNodeBlendSpeed"), bioState = eb.IsA(n, "BioAnimNodeBlendState");
        if ((bioSpeed || bioState) && nList < 12) {
            std::string nm = eb.FNameToString(Field<FNameRaw>(n, AnimNode_NodeName));
            if (nm.empty() || nm == "None") nm = eb.Name(eb.ClassOf(n));
            char t[128];
            if (bioSpeed) snprintf(t, sizeof t, " speed %.0f (type %u, start %.0f%s%s) w%.2f", Field<float>(n, BlendSpeed_Current),   // v0.20.97
                                   Field<uint8_t>(n, BlendSpeed_SpeedType), Field<float>(n, BlendSpeed_StartSpeed),
                                   (Field<uint32_t>(n, BlendSpeed_Flags) & 1) ? ", starting" : "", (Field<uint32_t>(n, BlendSpeed_Flags) & 2) ? ", started" : "", w);
            else snprintf(t, sizeof t, " state %d w%.2f", Field<int32_t>(n, BlendState_ActiveChild), w);
            std::string best; float bw = -1.f;
            for (int i = 0; i < ch.Count && ch.Data; ++i) {
                const uint8_t* c = ch.Data + i * AnimBlendChild_Size;
                const float cw = *reinterpret_cast<const float*>(c + AnimBlendChild_Weight);
                if (cw > bw) { bw = cw; best = eb.FNameToString(*reinterpret_cast<const FNameRaw*>(c + AnimBlendChild_Name)); }
            }
            char u[48]; snprintf(u, sizeof u, " (top %s %.2f)", best.c_str(), bw);
            lists += std::string(nList ? "; " : "") + nm + t + u;
            ++nList;
        } else if (eb.IsA(n, "AnimNodeBlendList") && nList < 12) {
            const int ai = Field<int32_t>(n, AnimBlendList_ActiveChild);
            std::string nm = eb.FNameToString(Field<FNameRaw>(n, AnimNode_NodeName));
            if (nm.empty() || nm == "None") nm = eb.Name(eb.ClassOf(n));
            std::string cn = (ai >= 0 && ai < ch.Count && ch.Data) ? eb.FNameToString(*reinterpret_cast<const FNameRaw*>(ch.Data + ai * AnimBlendChild_Size + AnimBlendChild_Name)) : std::string("?");
            char t[40]; snprintf(t, sizeof t, " w%.2f", w);
            lists += std::string(nList ? "; " : "") + nm + " -> " + std::to_string(ai) + " " + cn + t;
            ++nList;
        }
        for (int i = ch.Count - 1; i >= 0 && ch.Data; --i) {
            const uint8_t* c = ch.Data + i * AnimBlendChild_Size;
            // v0.20.47 (000706): no child-weight prune: an additive node's base input reads weight 0 while it is the whole
            // pose (every walk was hidden under AddEyeballNoise's "Base Anim Input w0.00"); the node's own TotalWeight decides
            stack.push_back({ *reinterpret_cast<UObject* const*>(c + AnimBlendChild_Anim), depth + 1 });
        }
    }
    Log("Probe: animwatch " + eb.NameWithNumber(p) + b + "; sequences " + std::to_string(nSeq) + " [" + seqs + "]; lists [" + lists + "]" +
        (root ? "" : " (no anim tree)"));
}

void Stage1Probe::AnimTree(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    std::istringstream in(args);
    std::string what;
    in >> what;
    APawn* p = FindPawn(what);
    if (!p) { Log("Probe: animtree <tag|name|squad name|hostbody|player>: no pawn called '" + what + "' here"); return; }
    UObject* beh = eb.IsA(p, "BioPawn") ? Field<UObject*>(p, BioPawn_Behavior) : nullptr;
    if (beh && !eb.IsA(beh, "BioPawnBehavior")) beh = nullptr;
    const FVector v = Field<FVector>(p, Actor_Velocity), a = Field<FVector>(p, Actor_Acceleration);
    AController* c = eb.ControllerOf(p);
    char b[400];
    snprintf(b, sizeof b, ": velocity %.0f, acceleration %.0f, physics %u, walk flags %08x, controller %s; behavior action state %d, move start %.2f, move stop %.2f, "
             "speed snapshot %.0f, start snapshot %.2f, desired max speed %.2f",
             v.Size(), a.Size(), Field<uint8_t>(p, Actor_Physics), Field<uint32_t>(p, Pawn_WalkFlags), c ? eb.Name(eb.ClassOf(c)) : "none",
             beh ? Field<uint8_t>(beh, EpicBehavior_CurrentActionState) : -1, beh ? Field<float>(beh, PawnBehavior_MoveStartElapsed) : -1.f,
             beh ? Field<float>(beh, PawnBehavior_MoveStopElapsed) : -1.f, beh ? Field<float>(beh, PawnBehavior_AnimMoveSpeedSnapshot) : -1.f,
             beh ? Field<float>(beh, PawnBehavior_StartSpeedSnapshot) : -1.f, beh ? Field<float>(beh, PawnBehavior_DesiredMaxSpeed) : -1.f);
    Log("Probe: animtree " + eb.NameWithNumber(p) + b);
    UObject* mesh = Field<UObject*>(p, Pawn_Mesh);
    UObject* root = (mesh && eb.IsLiveObject(mesh) && eb.IsA(mesh, "SkeletalMeshComponent")) ? Field<UObject*>(mesh, SkelMeshComp_Animations) : nullptr;
    if (!root || !eb.IsLiveObject(root)) { Log("Probe: animtree: no anim tree"); return; }
    std::vector<std::pair<UObject*, int>> stack{ { root, 0 } };
    std::vector<UObject*> seen;
    int lines = 0;
    while (!stack.empty() && lines < 300) {
        auto [n, depth] = stack.back(); stack.pop_back();
        if (!n || !eb.IsLiveObject(n) || std::find(seen.begin(), seen.end(), n) != seen.end()) continue;
        seen.push_back(n);
        std::string nm = eb.FNameToString(Field<FNameRaw>(n, AnimNode_NodeName));
        std::string t = std::string(static_cast<size_t>(std::min(depth, 30)), '.') + eb.Name(eb.ClassOf(n)) + (nm.empty() || nm == "None" ? std::string("") : " '" + nm + "'");
        char x[200];
        snprintf(x, sizeof x, " w%.2f", Field<float>(n, AnimNode_TotalWeight));
        t += x;
        if (eb.IsA(n, "AnimNodeSequence")) {
            snprintf(x, sizeof x, " seq %s r%.2f t%.2f%s", eb.FNameToString(Field<FNameRaw>(n, AnimSeq_Name)).c_str(), Field<float>(n, AnimSeq_Rate),
                     Field<float>(n, AnimSeq_CurrentTime), (Field<uint32_t>(n, AnimSeq_Flags) & 1) ? "" : " stopped");
            t += x;
        }
        if (eb.IsA(n, "AnimNodeBlendList")) { snprintf(x, sizeof x, " active %d", Field<int32_t>(n, AnimBlendList_ActiveChild)); t += x; }
        if (eb.IsA(n, "BioAnimNodeBlendByAction")) { snprintf(x, sizeof x, " current node %u", Field<uint8_t>(n, BlendByAction_CurrentAnimNode)); t += x; }
        // v0.21.138 (K2: does an AI henchman's gun-aim node ever pitch?): a BioAnimNodeBlendByAim's yaw, target yaw, pitch and update throttle
        if (eb.IsA(n, "BioAnimNodeBlendByAim")) {
            snprintf(x, sizeof x, " aim yaw %.3f target %.3f pitch %.3f ttu %.2f", Field<float>(n, BlendByAim_Yaw), Field<float>(n, BlendByAim_TargetYaw),
                     Field<float>(n, BlendByAim_Pitch), Field<float>(n, BlendByAim_TimeToUpdate));
            t += x;
        }
        if (eb.IsA(n, "BioAnimNodeBlendBase")) {
            snprintf(x, sizeof x, " last %d target %d tw%.2f", Field<int32_t>(n, BioBlend_LastChild), Field<int32_t>(n, BioBlend_TargetChild), Field<float>(n, BioBlend_TargetWeight));
            t += x;
        }
        if (eb.IsA(n, "BioAnimNodeBlendState")) {
            UObject* sb = Field<UObject*>(n, BlendState_Behavior);
            snprintf(x, sizeof x, " state active %d behavior ", Field<int32_t>(n, BlendState_ActiveChild));
            t += x + (sb && eb.IsLiveObject(sb) ? std::string(eb.Name(eb.ClassOf(sb))) : std::string("none"));
            if (sb && eb.IsLiveObject(sb) && eb.IsA(sb, "BioAnimNodeBlendStateMovementBehavior")) {
                snprintf(x, sizeof x, " (last phys %d, flags %08x)", Field<int32_t>(sb, StateMoveBeh_LastPhys), Field<uint32_t>(sb, StateMoveBeh_Flags));
                t += x;
            }
        }
        if (eb.IsA(n, "BioAnimNodeBlendScalar")) {
            UObject* sb = Field<UObject*>(n, BlendScalar_Behavior);
            snprintf(x, sizeof x, " scalar %.2f -> %.2f behavior ", Field<float>(n, BlendScalar_Current), Field<float>(n, BlendScalar_Target));
            t += x + (sb && eb.IsLiveObject(sb) ? std::string(eb.Name(eb.ClassOf(sb))) : std::string("none"));
        }
        if (eb.IsA(n, "BioAnimNodeBlendSpeed")) {   // v0.20.97: its type, walk/run speeds, start speed and flags too
            snprintf(x, sizeof x, " speed %.0f type %u walk %.0f run %.0f start %.0f flags %x", Field<float>(n, BlendSpeed_Current), Field<uint8_t>(n, BlendSpeed_SpeedType),
                     Field<float>(n, BlendSpeed_WalkSpeed), Field<float>(n, BlendSpeed_RunSpeed), Field<float>(n, BlendSpeed_StartSpeed), Field<uint32_t>(n, BlendSpeed_Flags));
            t += x;
        }
        if (eb.IsA(n, "AnimNodeBlendBase")) {
            const auto& ch = Field<TArray<uint8_t>>(n, AnimBlend_Children);
            t += " children " + std::to_string(ch.Count);
            for (int i = 0; i < ch.Count && i < 10 && ch.Data; ++i) {
                const uint8_t* cc = ch.Data + i * AnimBlendChild_Size;
                snprintf(x, sizeof x, "%s%d %s w%.2f", i ? ", " : ": ", i, eb.FNameToString(*reinterpret_cast<const FNameRaw*>(cc + AnimBlendChild_Name)).c_str(),
                         *reinterpret_cast<const float*>(cc + AnimBlendChild_Weight));
                t += x;
            }
            if (depth < 40)
                for (int i = ch.Count - 1; i >= 0 && ch.Data; --i)
                    stack.push_back({ *reinterpret_cast<UObject* const*>(ch.Data + i * AnimBlendChild_Size + AnimBlendChild_Anim), depth + 1 });
        }
        Log("Probe: animtree " + t);
        ++lines;
    }
    Log("Probe: animtree: " + std::to_string(lines) + " nodes" + (stack.empty() ? std::string("") : std::string(" (stopped at 300)")));
}

void Stage1Probe::WalkTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = eb.PlayerPawn();
    const double dt = std::min(0.1, (now - m_walkLastMs) / 1000.0);
    m_walkLastMs = now;
    auto covered = [&]() {
        if (!me) return std::string();
        FVector d = eb.Location(me) - m_walkFrom; d.Z = 0;
        char b[60]; snprintf(b, sizeof b, " (%.0f units from the start)", d.Size()); return std::string(b);
    };
    if (!me || now >= m_walkUntilMs) { m_walkUntilMs = 0; Log("Probe: walk: done" + covered()); return; }
    const FVector l = eb.Location(me);
    double yaw = eb.Rotation(me).Yaw * 6.283185307179586 / 65536.0;
    double left = -1;
    if (m_walkTarget) {
        if (eb.WorldEpoch() != m_walkTargetEpoch || !eb.IsLiveObject(m_walkTarget) || eb.IsPendingKill(m_walkTarget)) {
            m_walkUntilMs = 0; Log("Probe: walk to: the target is gone" + covered()); return;
        }
        FVector d = eb.Location(m_walkTarget) - l; d.Z = 0;
        left = d.Size();
        if (left < 120.0) {
            m_walkUntilMs = 0;
            Field<FVector>(me, Actor_Velocity) = FVector(0, 0, 0);
            Log("Probe: walk to: arrived, " + std::to_string(static_cast<int>(left)) + " units from it" + covered());
            return;
        }
        yaw = std::atan2(d.Y, d.X);
        const int32_t uyaw = static_cast<int32_t>(yaw * 32768.0 / 3.14159265358979);
        if (UObject* pc = eb.PC()) Field<FRotator>(pc, Actor_Rotation).Yaw = uyaw;   // the PC turns our pawn to its view
        FRotator body = eb.Rotation(me);
        body.Yaw = uyaw;
        Parms::SetRotation r{ { body.Pitch, body.Yaw, body.Roll }, 0 };
        eb.Call(me, "SetRotation", "Actor", &r);
    }
    const double vx = m_walkDir * m_walkSpeed * std::cos(yaw), vy = m_walkDir * m_walkSpeed * std::sin(yaw);
    Parms::SetLocation sl{};
    sl.NewLocation = { static_cast<float>(l.X + vx * dt), static_cast<float>(l.Y + vy * dt), l.Z };
    eb.Call(me, "SetLocation", "Actor", &sl);
    FVector& v = Field<FVector>(me, Actor_Velocity);
    v.X = static_cast<float>(vx); v.Y = static_cast<float>(vy);
    if (!sl.ReturnValue) { m_walkUntilMs = 0; Log("Probe: walk: stopped (SetLocation refused: a wall?)" + covered()); return; }
    if (now >= m_walkNextLogMs) {
        m_walkNextLogMs = now + 2000.0;
        char b[160];
        if (left >= 0) snprintf(b, sizeof b, "Probe: walk: at (%.0f, %.0f, %.0f), %.0f units to go", l.X, l.Y, l.Z, left);
        else snprintf(b, sizeof b, "Probe: walk: at (%.0f, %.0f, %.0f)", l.X, l.Y, l.Z);
        Log(b + covered());
    }
}

// fight: the nearest living hostiles (Pawn.IsHostile from Shepard): distance, health, controller state, whether they are
// in combat (Controller.IsInCombat) and what they target (BioAiController.GetTarget).
void Stage1Probe::Fight() {
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = eb.PlayerPawn();
    if (!me) { Log("Probe: fight: no player pawn"); return; }
    const std::vector<APawn*> squad = SquadMembers();
    struct H { float d; APawn* p; };
    std::vector<H> hs;
    int others = 0;
    for (APawn* p : eb.CollectPawns()) {
        if (p == me || std::find(squad.begin(), squad.end(), p) != squad.end() || PawnIsDead(p)) continue;
        Parms::IsHostile h{ p, 0 };
        eb.Call(me, "IsHostile", "Pawn", &h);
        if (!h.ReturnValue) { ++others; continue; }
        hs.push_back({ (eb.Location(p) - eb.Location(me)).Size(), p });
    }
    std::sort(hs.begin(), hs.end(), [](const H& a, const H& b) { return a.d < b.d; });
    for (size_t i = 0; i < hs.size() && i < 5; ++i) {
        APawn* p = hs[i].p;
        AController* c = eb.ControllerOf(p);
        Parms::ObjectReturn tg{};
        if (c && eb.IsA(c, "BioAiController")) eb.Call(c, "GetTarget", "BioAiController", &tg);
        char b[160];
        snprintf(b, sizeof(b), " %.0f units, health %.0f, in combat %u", hs[i].d, BehaviorHealth(p), InCombat(c));
        Log("Probe: fight:   " + eb.FullPath(p) + " (" + eb.Name(eb.ClassOf(p)) + ", tag " + eb.FNameToString(eb.TagOf(p)) + ")" + b +
            ", ctrl " + (c ? std::string(eb.Name(eb.ClassOf(c))) + " state " + StateOf(c) : std::string("None")) +
            ", target " + (tg.ReturnValue ? eb.NameWithNumber(static_cast<UObject*>(tg.ReturnValue)) : std::string("none")));
    }
    Log("Probe: fight: " + std::to_string(hs.size()) + " living hostiles, " + std::to_string(others) + " other pawns; Shepard in combat " +
        std::to_string(InCombat(eb.ControllerOf(me))) + (hs.empty() ? std::string() : "; 'goto " + eb.NameWithNumber(hs[0].p) + "' reaches the nearest"));
}

// targetable <tag> on|off: the caster-side fix for "John Shepard / Talk" over the host's Shepard while a squadmate is
// possessed (WORKLIST 4.3). off = m_bTargetableOverride TRUE + m_bTargetable FALSE (what the Mako entry does to its
// passengers); on = override FALSE (what leaving the Mako does). GetTargetable shows the result.
void Stage1Probe::Targetable(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    std::istringstream in(args);
    std::string tag, onoff;
    in >> tag >> onoff;
    APawn* p = FindPawn(tag);
    UObject* beh = BehaviorOf(p);
    if (!beh || !eb.IsA(beh, "BioActorBehavior")) { Log("Probe: targetable <tag> on|off: no BioPawn with a behavior"); return; }
    uint32_t& f = Field<uint32_t>(beh, Behavior_Flags274);
    const uint32_t before = f;
    if (Lower(onoff) == "off") { f |= Behavior_bTargetableOverride; f &= ~Behavior_bTargetable; }
    else if (Lower(onoff) == "on") { f &= ~(Behavior_bTargetableOverride | Behavior_bTargetable); }
    Parms::BoolReturn r{ 0 };
    const bool called = eb.Call(beh, "GetTargetable", "BioActorBehavior", &r);
    char b[160];
    snprintf(b, sizeof(b), ": flags 0x%X -> 0x%X; GetTargetable called %d, returned %u", before, f, called ? 1 : 0, r.ReturnValue);
    Log("Probe: targetable " + eb.NameWithNumber(p) + " " + onoff + b);
}

// invulnerable <tag> on|off: BioActorBehavior.MakeInvulnerable (what the Mako does to its passengers), IsInvulnerable after;
// keeps Shepard alive while one-PC runs stand next to hostiles (000042: a krogan killed him during the casts).
// min1 <tag> on|off: m_bMin1Health + m_bMin1HealthOverride (behavior 0x274: 0x20 / 0x10), IsMin1Health after (RESEARCH_LE1 C3).
void Stage1Probe::Protect(const std::string& args, bool invulnerable) {
    EngineBridge& eb = EngineBridge::Get();
    std::istringstream in(args);
    std::string tag, onoff;
    in >> tag >> onoff;
    APawn* p = FindPawn(tag);
    UObject* beh = BehaviorOf(p);
    const char* what = invulnerable ? "invulnerable" : "min1";
    const std::string o = Lower(onoff);
    if (!beh || !eb.IsA(beh, "BioActorBehavior") || (o != "on" && o != "off")) { Log(std::string("Probe: ") + what + " <tag> on|off: no BioPawn with a behavior"); return; }
    bool called = false;
    Parms::BoolReturn r{ 0 };
    if (invulnerable) {
        Parms::BoolParm b{ o == "on" ? 1u : 0u };
        called = eb.Call(beh, "MakeInvulnerable", "BioActorBehavior", &b);
        eb.Call(beh, "IsInvulnerable", "BioActorBehavior", &r);
    } else {
        uint32_t& f = Field<uint32_t>(beh, Behavior_Flags274);
        if (o == "on") f |= Behavior_bMin1Health | Behavior_bMin1HealthOverride;
        else f &= ~(Behavior_bMin1Health | Behavior_bMin1HealthOverride);
        called = true;
        eb.Call(beh, "IsMin1Health", "BioActorBehavior", &r);
    }
    Log(std::string("Probe: ") + what + " " + eb.NameWithNumber(p) + " " + o + ": done " + std::to_string(called) + ", now " +
        std::to_string(r.ReturnValue) + ", health " + std::to_string(BehaviorHealth(p)));
}

// v0.20.0 (Track 3 item 10): a squadmate's unspent talent points (BioAttributesPawnParty.m_TalentPoints) and its talents as
// the co-op squad menu reads them (PortGame::RankRows). `n` sets the points first: a test aid for saves with none to spend.
void Stage1Probe::TalentPoints(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    std::istringstream in(args);
    std::string tag, n;
    in >> tag >> n;
    APawn* p = FindPawn(tag);
    UObject* beh = (p && eb.IsA(p, "BioPawn")) ? Field<UObject*>(p, BioPawn_Behavior) : nullptr;
    UObject* attr = (beh && eb.IsA(beh, "BioEpicPawnBehavior")) ? Field<UObject*>(beh, EpicBehavior_PawnAttributes) : nullptr;
    if (!attr || !eb.IsA(attr, "BioAttributesPawnParty")) { Log("Probe: talentpoints " + tag + ": no party pawn with talent attributes"); return; }
    int32_t& points = Field<int32_t>(attr, PartyAttributes_TalentPoints);
    const int before = points;
    if (!n.empty()) points = std::atoi(n.c_str());
    std::vector<PortGame::RankRow> rows;
    int menuPoints = -1;
    const bool ok = PortGame::RankRows(p, rows, menuPoints);
    std::string line = "Probe: talentpoints " + eb.NameWithNumber(p) + ": " + std::to_string(before) + (n.empty() ? "" : " -> " + std::to_string(points)) +
                       " unspent; squad menu " + (ok ? std::to_string(menuPoints) + " points, " + std::to_string(rows.size()) + " talents:" : std::string("reads none"));
    for (const auto& r : rows)
        line += " [" + r.power + " " + std::to_string(r.rank) + (r.locked ? " locked" : "") + (r.nextCost > 0 ? " +" : " max") + "]";
    Log(line);
}

void Stage1Probe::Run(const std::string& line) {
    EngineBridge& eb = EngineBridge::Get();
    const size_t sp = line.find(' ');
    const std::string cmd = Lower(line.substr(0, sp));
    std::string arg = sp == std::string::npos ? "" : line.substr(sp + 1);
    const size_t a = arg.find_first_not_of(' ');
    arg = a == std::string::npos ? "" : arg.substr(a);
    Log("Probe (ME1): command file: " + line);
    if (cmd == "help") {
        Log("Probe (ME1): globals | threads [s] | nativeinfo <Owner.Function> | mode | dumppawns | dumpsquad | streaming [filter] | "
            "hp [tag] | sethp|setsh <tag> <percent> | tp [units] | pausewatch [on|off] | convinfo | functrace <s> [filter] | convwatch [on|off] | saveinfo | "
            "loadrecent <career> | saverecords [career] | quit | v0.16.5: findname <s> | aioff <tag> | aion <tag> | nopause [on|off] | powers [tag] | "
            "cast <tag> <power|any> [target|nearest|none] | plot <id|scan> | keybinds [filter|=key] | v0.16.6: aiinfo <tag> | aipause <tag> | "
            "aiunpause <tag> | aiswap <tag> | airestore <tag> | watchpawn <tag> [s] | v0.16.7: possess <tag> | handback | leader <tag|shepard> | "
            "v0.16.8: goto <nearest|tag|name|path|factory|hub:<filter>> [units] | fight | targetable <tag> on|off | cast ... [order|ai] | invulnerable <tag> on|off | min1 <tag> on|off | "
            "v0.19.11: reply <wheel position> [queue|select] | v0.20.0: talentpoints <tag> [n] | v0.20.25: face <tag|name|nearest> [s] | v0.20.26: fire [s|off] | v0.20.33: shepcopy [class|hench|follow [s]|look [fix]|light [reset|share|rebind|reattach|recreate|full]|turn [deg]|remove] | v0.20.35: station <tag|name> [leave 1|2] | v0.20.36: walk <s|off> [speed] [back] | v0.20.38: walk to <tag|name|path|hub:<filter>> [speed] [s] | v0.20.43: animwatch <tag|name|off> [s] | v0.20.46: animtree <tag|name|hostbody|player> | v0.20.48: bodymove [bits] | v0.20.97: animspeed <pawn> [0|1|2] | v0.20.49: gear <pawn> [set <group> <key>] | mods <pawn> [set <group> <slot> <key|none>] | v0.20.58: store [list [filter]|open [filter]|buy <n>|sell <n>] | v0.20.61: cover watch <pawn> [s] | cover set <pawn> <state> <type> <action> [s] | cover off | v0.20.63: cover crouch <pawn> on|off");
    } else if (cmd == "globals") Globals();
    else if (cmd == "quicksave") {   // v0.21.39 (me1-qa 001496: the relay's F5 wrote no save mid-session): BioPlayerController.QuickSave
        const bool ok = EngineBridge::Get().QuickSave();
        Log(std::string("Probe: quicksave: ") + (ok ? "QuickSave called (the game writes the career's QuickSave.pcsav if it can save here)" : "QuickSave FAILED"));
    }
    else if (cmd == "squadmenu") PortSquadMenuProbe(arg);   // v0.21.36 (B3): the squad menu by probe (Port/PortUI.cpp)
    else if (cmd == "threads") {
        const double s = arg.empty() ? 5.0 : std::max(1.0, std::atof(arg.c_str()));
        m_threadsStartMs = EngineBridge::NowMs();
        m_threadsUntilMs = m_threadsStartMs + s * 1000.0;
        m_threadsTicks = 0;
        Log("Probe: threads: game thread tid " + std::to_string(GetCurrentThreadId()) + "; counting ticks for " + std::to_string(static_cast<int>(s)) + " s");
    }
    else if (cmd == "nativeinfo") NativeInfo(arg);
    else if (cmd == "mode") {
        const int m = eb.CurrentGameMode();
        Log("Probe: mode " + std::to_string(m) + " (" + ModeName(m) + "), map " + eb.MapName());
    }
    else if (cmd == "dumppawns") eb.DumpPawnsToLog();
    else if (cmd == "dumpsquad") DumpSquad();
    else if (cmd == "streaming") Streaming(arg);
    else if (cmd == "medigel") { if (arg.find("hud") != std::string::npos) MedigelLE1::LogHud(); else MedigelLE1::RequestHeal("probe"); }   // v0.21.204: client: ask the host for one; "hud" (v0.21.206): what the HUD holds
    else if (cmd == "store") StoreLE1::Probe(arg);   // v0.20.58 (QA after 000833)
    else if (cmd == "cover") CoverLE1::Probe(arg);   // v0.20.61 (review O3)
    else if (cmd == "native") NativeProbe(arg);   // v0.21.102 (D6/D7 research)
    else if (cmd == "galaxy") GalaxyLE1::Probe(arg);   // v0.20.115 (the galaxy-map line)
    else if (cmd == "hp") Health(arg);
    else if (cmd == "sethp" || cmd == "setsh") SetPool(arg, cmd == "setsh");
    else if (cmd == "helmet") Helmet(arg);   // v0.21.148 (row I.2)
    else if (cmd == "actorinfo") {   // v0.21.63 (B7: the elevator car unseen on clients): `actorinfo <path filter>`, up to 12 live actors
        EngineBridge& eb = EngineBridge::Get();
        std::string f = arg;
        for (char& ch : f) ch = static_cast<char>(tolower(static_cast<unsigned char>(ch)));
        UClass* cls = eb.FindClass("Actor");
        TArray<UObject*>* objs = eb.GObjects();
        int n = 0;
        for (int32_t i = 0; !f.empty() && cls && objs && objs->Data && i < objs->Count && n < 12; ++i) {
            UObject* o = objs->Data[i];
            if (!o || !eb.IsA(o, cls) || eb.IsPendingKill(o) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
            const std::string path = eb.FullPath(o, 8);
            std::string low = path;
            for (char& ch : low) ch = static_cast<char>(tolower(static_cast<unsigned char>(ch)));
            if (low.find(f) == std::string::npos) continue;
            ++n;
            const FVector at = eb.Location(static_cast<AActor*>(o));
            UObject* base = Field<UObject*>(o, Actor_Base);
            const size_t dot = path.find('.');
            const std::string pkg = dot == std::string::npos ? path : path.substr(0, dot);
            char b2[260];
            snprintf(b2, sizeof b2, " (%s) at (%.0f, %.0f, %.0f), hidden %d, physics %u, last rendered %.2f (now %.2f); level %s state %d",
                     eb.Name(eb.ClassOf(o)), at.X, at.Y, at.Z, (Field<uint32_t>(o, Actor_HiddenFlags) & Actor_bHidden) ? 1 : 0,
                     static_cast<unsigned>(Field<uint8_t>(o, Actor_Physics)), Field<float>(o, Actor_LastRenderTime), eb.WorldInfo() ? Field<float>(eb.WorldInfo(), WorldInfo_TimeSeconds) : -1.0f, pkg.c_str(), eb.StreamingLevelState(pkg));
            Log("Probe: actorinfo " + path + b2 + "; base " + (base && eb.IsLiveObject(base) ? eb.NameWithNumber(base) : std::string("none")));
        }
        Log("Probe: actorinfo '" + arg + "': " + std::to_string(n) + " actor(s)" + (n == 12 ? " (first 12)" : ""));
    }
    else if (cmd == "tp") Teleport(arg.empty() ? 200.0f : static_cast<float>(std::atof(arg.c_str())));
    else if (cmd == "wheel") {   // v0.20.135 (E134-1): our conversation wheel. `wheel` logs which reply category sits at each wheel
        // position (m_aReplyLocations) and the Investigate submenu's slots; `wheel <0-5>` clicks that position (the handler's own
        // SelectConversationEntry: at the top level the Investigate slot opens the submenu; in it, its Return slot goes back)
        EngineBridge& eb = EngineBridge::Get();
        UClass* cls = eb.FindClass("BioSFHandler_Conversation");
        UObject* h = nullptr;
        TArray<UObject*>* objs = eb.GObjects();
        for (int32_t i = 0; cls && objs && i < objs->Count && !h; ++i) {
            UObject* o = objs->Data[i];
            if (o && eb.ClassOf(o) == cls && !eb.IsPendingKill(o) && strncmp(eb.Name(o), "Default__", 9) != 0 &&
                (Field<uint32_t>(o, ConvHandler_Flags) & ConvHandler_bDisplayingWheel))
                h = o;
        }
        if (!h) { Log("Probe: wheel: no conversation wheel on screen"); return; }
        const uint32_t flags = Field<uint32_t>(h, ConvHandler_Flags);
        std::string cats, inv;
        for (int i = 0; i < 6; ++i) {
            cats += (i ? " " : "") + std::to_string(i) + ":" + std::to_string(Field<int32_t>(h, ConvHandler_ReplyLocations + 4 * i));
            inv += (i ? " " : "") + std::to_string(i) + ":" + std::to_string(Field<int32_t>(h, ConvHandler_InvestigateLocations + 4 * i));
        }
        Log("Probe: wheel: " + eb.NameWithNumber(h) + (flags & ConvHandler_bInvestigateSubMenu ? " in the Investigate submenu" : " at the top level") +
            "; position:category " + cats + " (category 5 = Investigate); submenu slot:position " + inv + " (slot 0 = Return)");
        if (arg.empty()) return;
        const int pos = std::atoi(arg.c_str());
        if (pos < 0 || pos > 5) { Log("Probe: wheel: position 0-5 (0 middle right, 1 bottom right, 2 bottom left, 3 middle left, 4 top left, 5 top right)"); return; }
        Parms::SelectConversationEntry p{ static_cast<uint8_t>(pos), {}, 0 };
        const bool called = eb.Call(h, "SelectConversationEntry", "BioSFHandler_Conversation", &p);
        Log("Probe: wheel " + std::to_string(pos) + ": SelectConversationEntry " + (called ? "returned " + std::to_string(p.ReturnValue) : std::string("FAILED")) +
            "; now " + ((Field<uint32_t>(h, ConvHandler_Flags) & ConvHandler_bInvestigateSubMenu) ? "in the Investigate submenu" : "at the top level"));
    }
    else if (cmd == "copydraw") {   // v0.21.178: `copydraw ready|noready`: a copy's draw with or without its AI's ReadyMode
        if (arg == "guard" || arg == "noguard") PortGame::SetCopyDrawGuardLE1(arg == "guard");   // v0.21.179
        else if (arg == "awayguard" || arg == "noawayguard") PortGame::SetCopyAwayGuardLE1(arg == "awayguard");   // v0.21.185
        else if (arg == "squadtick" || arg == "nosquadtick") PortGame::SetCopySquadTickLE1(arg == "squadtick");   // v0.21.196
        else if (arg != "ready" && arg != "noready") Log("Probe: copydraw ready|noready|guard|noguard|awayguard|noawayguard|squadtick|nosquadtick");
        else PortGame::SetCopyDrawModeLE1(arg == "noready");
    }
    else if (cmd == "stancetrace") {   // v0.21.195: `stancetrace on|off`: what sets a played copy's stance
        if (arg == "on" || arg == "off") SetStanceTraceLE1(arg == "on");
        else Log("Probe: stancetrace on|off");
    }
    else if (cmd == "doorinfo") DoorInfoLE1(arg);   // v0.21.199: `doorinfo [door name]`
    else if (cmd == "doorset") {                    // v0.21.199: `doorset <door name> force|cycle`
        const size_t sp = arg.find(' ');
        DoorSetLE1(arg.substr(0, sp), sp == std::string::npos ? std::string() : arg.substr(sp + 1));
    }
    else if (cmd == "castaim") {   // v0.21.190 (E2269-3): `castaim on|off`: our own cast pointed at its order's target
        if (arg == "on" || arg == "off") PortGame::SetOwnCastAimLE1(arg == "on");
        else Log("Probe: castaim on|off");
    }
    else if (cmd == "holstermode") {   // v0.21.173: `holstermode game|ours`: a copy's put-away left to the game's holster select, or ours
        if (arg != "game" && arg != "ours") Log("Probe: holstermode game|ours");
        else PortGame::SetCopyHolsterModeLE1(arg == "game");
    }
    else if (cmd == "itempics") {   // v0.21.142 (J5 makers): `itempics [tag]` (default our pawn) logs the item picture numbers
        EngineBridge& eb = EngineBridge::Get();
        PortGame::ItemPicturesProbeLE1(arg.empty() ? eb.PlayerPawn() : FindPawn(arg));
    }
    else if (cmd == "holster") {   // v0.20.134/136 (8 Nov 18:59, a weapon out on the other screen): `holster` puts our pawn's weapon away,
        // `holster draw` draws it, the way a copy follows its player (the WeaponSupport's take: SquadMenuLE1.cpp)
        EngineBridge& eb = EngineBridge::Get();
        APawn* me = eb.PlayerPawn();
        const PortGame::WeaponSupport* ws = PortGame::GetWeaponSupport();
        if (!me || !ws || !ws->held || !ws->take) { Log("Probe: holster: no pawn of ours or no weapon support"); return; }
        // v0.21.142 (me1-qa: the relay has no mouse wheel; J4): `holster prev|next` runs the game's own wheel step,
        // SFXGameModeDefault.PrevWeapon / NextWeapon (exec, bound to MouseScrollUp / Down) on the Default mode object
        if (Lower(arg) == "prev" || Lower(arg) == "next") {
            UObject* pc = eb.PC();
            UObject* mgr = pc && eb.IsA(pc, "BioPlayerController") ? Field<UObject*>(pc, BioPC_GameModeManager) : nullptr;
            TArray<UObject*>* modes = mgr && eb.IsLiveObject(mgr) ? &Field<TArray<UObject*>>(mgr, GameModeManager_GameModes) : nullptr;
            UObject* def = modes && modes->Data && modes->Count > 0 ? modes->Data[0] : nullptr;
            if (!def || !eb.IsLiveObject(def) || !eb.IsA(def, "SFXGameModeDefault")) { Log("Probe: holster " + arg + ": no SFXGameModeDefault object"); return; }
            const std::string before = ws->held(me);
            alignas(8) uint8_t frame[64] = {};   // the exec function's locals (MyBP, WeaponIdx, Active)
            const char* fn = Lower(arg) == "prev" ? "PrevWeapon" : "NextWeapon";
            Hooks::NoteWheel(Lower(arg) == "prev" ? -1 : 1);   // v0.21.143: as the wheel's own message would (J4's retarget)
            const bool called = eb.Call(def, fn, "SFXGameModeDefault", frame);
            Log("Probe: holster " + arg + ": " + eb.NameWithNumber(me) + " '" + before + "', SFXGameModeDefault." + fn + (called ? " called" : " FAILED") +
                ", now '" + ws->held(me) + "' (a switch in combat completes over the next ticks)");
            return;
        }
        const std::string before = ws->held(me);
        if (before.size() < 6) { Log("Probe: holster: " + eb.NameWithNumber(me) + " holds no quick-slot weapon ('" + before + "')"); return; }
        const bool draw = Lower(arg) == "draw";
        // v0.21.71 (me1-qa 001622: keys 1/3 switched nothing on the relay): `holster slot <0-3>` draws that quick slot's weapon
        const bool slot = Lower(arg).rfind("slot ", 0) == 0 && arg.size() > 5 && arg[5] >= '0' && arg[5] <= '3';
        const std::string want = slot ? std::string("slot:") + arg[5] : before.substr(0, 6) + (draw ? "" : " away");
        const bool ok = ws->take(me, want);
        Log("Probe: holster" + std::string(slot ? " " + arg : draw ? " draw" : "") + ": " + eb.NameWithNumber(me) + " '" + before + "' -> asked '" + want + "' (" +
            (ok ? "taken" : "refused") + "), now '" + ws->held(me) + "'");
    }
    else if (cmd == "fallout") {   // v0.20.132 (DECISIONS 48da736d): our own pawn put [dz] units below the level's KillZ (default 300),
        // so the engine's own fall check runs (Engine Pawn.FellOutOfWorld: Health -1, Died, past the 1-HP floor). Research: what a
        // client's own fall does today. `fallout info` only logs KillZ and our height.
        EngineBridge& eb = EngineBridge::Get();
        APawn* me = eb.PlayerPawn();
        UObject* wi = eb.WorldInfo();
        if (!me || !wi) { Log("Probe: fallout: no player pawn or WorldInfo"); return; }
        const float killZ = Field<float>(wi, ZoneInfo_KillZ);
        const FVector from = eb.Location(me);
        char line[240];
        snprintf(line, sizeof(line), "Probe: fallout: %s (%s) at z %.0f, the level's KillZ %.0f", eb.NameWithNumber(me).c_str(),
                 eb.NameWithNumber(reinterpret_cast<const UObject*>(eb.ClassOf(me))).c_str(), from.Z, killZ);
        Log(line);
        if (Lower(arg) == "info") return;
        const float dz = arg.empty() ? 300.0f : static_cast<float>(std::atof(arg.c_str()));
        Parms::SetLocation p{};
        p.NewLocation = { from.X, from.Y, killZ - (dz > 0 ? dz : 300.0f) };
        const bool called = eb.Call(me, "SetLocation", "Actor", &p);
        const FVector to = eb.Location(me);
        snprintf(line, sizeof(line), "Probe: fallout: SetLocation called %d, returned %u: now at z %.0f (the engine's fall check runs on its next move)",
                 called ? 1 : 0, p.ReturnValue, to.Z);
        Log(line);
    }
    else if (cmd == "pausewatch") {
        m_pauseWatch = Lower(arg) != "off";
        m_lastPause = -1;
        Log(std::string("Probe: pausewatch ") + (m_pauseWatch ? "on" : "off"));
    }
    else if (cmd == "convinfo") ConvInfo();
    else if (cmd == "reply") Reply(arg);   // v0.19.11 (Track 4.2)
    else if (cmd == "convwatch") {             // v0.16.8: the conversation's fields too, as ME2's convwatch
        m_convWatch = Lower(arg) != "off";
        m_lastConv = nullptr;
        m_lastEntry = m_lastSelected = m_lastDelayed = -99;
        eb.SetPeWatch(m_convWatch);
        Log("Probe: convwatch (fields + hook events) " + std::string(m_convWatch ? "on" : "off"));
    }
    else if (cmd == "commandmenu") {   // v0.20.90 (problem 2, research): the PC command menu (mode 4) for the pawn we play, as EnterCommandMenu would
        // EnterCommandMenu casts the pawn to SFXPawn_Player and does nothing for a possessed squadmate. This opens the mode the
        // same way, so a functrace can show what a pick in it does for that pawn (a local cast, or one our host path takes).
        UObject* pc = eb.PC();
        UObject* mgr = (pc && eb.IsA(pc, "BioPlayerController")) ? Field<UObject*>(pc, BioPC_GameModeManager) : nullptr;
        APawn* me = eb.PlayerPawn();
        if (!mgr || !me) { Log("Probe: commandmenu: no game mode manager or no pawn"); return; }
        // v0.20.91 (ME1 QA's 001017: the menu opened and stayed; a synthetic LeftShift release never reaches the game):
        // "close" / "wheel close" runs DisableMode, i.e. the mode's Deactivated -> ApplyTacticalOrders, as releasing the key does
        const bool close = arg.find("close") != std::string::npos;
        Parms::EnableMode m{};   // DisableMode's parms have the same layout (LExSDK LE1)
        m.Mode = static_cast<uint8_t>(arg.find("wheel") != std::string::npos ? 2 : 4);   // "wheel": the gamepad's power wheel (mode 2)
        const char* fn = close ? "DisableMode" : "EnableMode";
        // v0.20.92 (ME1 QA's 001019: a picked power never cast): the state SFXGameModeCommand.Deactivated tests
        // (IsInCombatActionState: only then ApplyTacticalOrders) and who the menu commands, before and after
        auto state = [&](const char* when) {
            struct { uint32_t ReturnValue; } r{ 0 };
            const bool c = eb.Call(me, "IsInCombatActionState", "BioPawn", &r);
            UObject* target = Field<UObject*>(pc, BioPC_CommandTarget);
            Log(std::string("Probe: commandmenu ") + when + ": " + eb.NameWithNumber(me) + " IsInCombatActionState " + (c ? std::to_string(r.ReturnValue) : std::string("not called")) +
                ", command target " + (target && eb.IsLiveObject(target) ? eb.NameWithNumber(target) : std::string("none")) +
                ", controller " + (eb.ControllerOf(me) ? eb.Name(eb.ClassOf(eb.ControllerOf(me))) : "none") + ", game mode " + std::to_string(static_cast<int>(eb.CurrentGameMode())));
            // v0.20.93 (ME1 QA's 001021: still no cast with IsInCombatActionState 1): each member's stored tactical order, the
            // record ApplyTacticalOrders carries out. A pick that stored nothing shows "action 0" at the close.
            UObject* squad = SquadOf(nullptr);
            if (!squad || !eb.IsA(squad, "BioBaseSquad")) { Log(std::string("Probe: commandmenu ") + when + ": no player squad"); return; }
            auto& arr = Field<TArray<uint8_t>>(squad, BioBaseSquad_Members);
            std::string orders;
            for (int i = 0; arr.Data && i < arr.Count && i < 8; ++i) {
                const uint8_t* md = arr.Data + static_cast<size_t>(i) * 0x74;
                if (!IsValidReadPtr(md, 0x74)) break;
                APawn* m = *reinterpret_cast<APawn* const*>(md + MemberData_SquadMember);
                APawn* t = *reinterpret_cast<APawn* const*>(md + MemberData_OrderedTarget);
                const uint32_t flags = *reinterpret_cast<const uint32_t*>(md + MemberData_Flags);
                orders += std::string(orders.empty() ? "" : "; ") + (m && eb.IsLiveObject(m) ? eb.NameWithNumber(m) : std::string("none")) +
                          " action " + std::to_string(md[MemberData_eAction]) + ((flags & MemberData_bActionOrderAssigned) ? " assigned" : " not assigned") +
                          " power " + eb.FNameToString(*reinterpret_cast<const Sdk::FNameRaw*>(md + MemberData_nmPower)) +
                          " target " + (t && eb.IsLiveObject(t) ? eb.NameWithNumber(t) : std::string("none"));
            }
            Log(std::string("Probe: commandmenu ") + when + " orders (" + eb.NameWithNumber(squad) + "): " + (orders.empty() ? "no members" : orders));
        };
        if (arg.find("orders") != std::string::npos) { state("now"); return; }   // v0.20.93: just log, the menu left as it is
        state("before");
        const bool ok = eb.Call(mgr, fn, "SFXGameModeManager", &m);
        state("after");
        Log(std::string("Probe: commandmenu: ") + fn + "(" + std::to_string(m.Mode) + ") for " + eb.NameWithNumber(me) + " (" + eb.Name(eb.ClassOf(me)) + "): " +
            (ok ? "called" : "NOT found") + "; game mode now " + std::to_string(static_cast<int>(eb.CurrentGameMode())));
    }
    else if (cmd == "functrace") {
        std::istringstream in(arg);
        double s = 10;
        std::string filter;
        in >> s;
        std::getline(in, filter);
        const size_t f = filter.find_first_not_of(' ');
        eb.StartFuncTrace(s, f == std::string::npos ? "" : filter.substr(f));
    }
    else if (cmd == "saveinfo") SaveInfo();
    else if (cmd == "loadrecent") LoadRecent(arg);
    else if (cmd == "saverecords") SaveRecords(arg);
    else if (cmd == "savenew") SaveNewLE1();   // v0.21.182
    else if (cmd == "goto") Goto(arg);
    else if (cmd == "face") Face(arg);
    else if (cmd == "fire") Fire(arg);
    else if (cmd == "shepcopy") ShepCopy(arg);
    else if (cmd == "station") Station(arg);
    else if (cmd == "walk") Walk(arg);
    else if (cmd == "mako") Mako(arg);   // v0.20.105 (D2)
    else if (cmd == "animwatch") AnimWatch(arg);
    else if (cmd == "cammode") Log("Probe: cammode: " + PortGame::CameraModeLE1());   // v0.21.58
    else if (cmd == "animtree") AnimTree(arg);
    else if (cmd == "animspeed") {   // v0.20.97 (ME1 QA's 001036, problem 7): a pawn's BioAnimNodeBlendSpeed nodes; `<pawn> <0|1|2>` sets their SpeedType
        std::istringstream in(arg);
        std::string what;
        int type = -1;
        in >> what >> type;
        APawn* p = FindPawn(what);
        if (!p) { Log("Probe: animspeed <tag|name|hostbody|player> [0 standard|1 starting|2 snapshot]: no pawn called '" + what + "' here"); return; }
        UObject* mesh = Field<UObject*>(p, Pawn_Mesh);
        UObject* root = (mesh && eb.IsLiveObject(mesh) && eb.IsA(mesh, "SkeletalMeshComponent")) ? Field<UObject*>(mesh, SkelMeshComp_Animations) : nullptr;
        if (!root || !eb.IsLiveObject(root)) { Log("Probe: animspeed: " + eb.NameWithNumber(p) + " has no anim tree"); return; }
        std::vector<std::pair<UObject*, int>> stack{ { root, 0 } };
        std::vector<UObject*> seen;
        int found = 0;
        while (!stack.empty() && seen.size() < 400) {
            auto [n, depth] = stack.back(); stack.pop_back();
            if (!n || !eb.IsLiveObject(n) || std::find(seen.begin(), seen.end(), n) != seen.end()) continue;
            seen.push_back(n);
            if (eb.IsA(n, "BioAnimNodeBlendSpeed")) {
                ++found;
                uint8_t& st = Field<uint8_t>(n, BlendSpeed_SpeedType);
                const unsigned was = st;
                if (type >= 0 && type <= 2) st = static_cast<uint8_t>(type);
                char x[200];
                snprintf(x, sizeof x, ": type %u%s, walk %.0f, run %.0f, speed %.0f, start %.0f, flags %x", was,
                         (type >= 0 && type <= 2) ? (" -> " + std::to_string(type)).c_str() : "", Field<float>(n, BlendSpeed_WalkSpeed),
                         Field<float>(n, BlendSpeed_RunSpeed), Field<float>(n, BlendSpeed_Current), Field<float>(n, BlendSpeed_StartSpeed), Field<uint32_t>(n, BlendSpeed_Flags));
                std::string nm = eb.FNameToString(Field<FNameRaw>(n, AnimNode_NodeName));
                Log("Probe: animspeed " + eb.NameWithNumber(p) + " '" + (nm.empty() ? std::string("None") : nm) + "'" + x);
            }
            if (eb.IsA(n, "AnimNodeBlendBase") && depth < 40) {
                const auto& ch = Field<TArray<uint8_t>>(n, AnimBlend_Children);
                for (int i = ch.Count - 1; i >= 0 && ch.Data && ch.Count < 64; --i)
                    stack.push_back({ *reinterpret_cast<UObject* const*>(ch.Data + i * AnimBlendChild_Size + AnimBlendChild_Anim), depth + 1 });
            }
        }
        Log("Probe: animspeed " + eb.NameWithNumber(p) + ": " + std::to_string(found) + " speed node(s)" + (type >= 0 && type <= 2 ? " set to type " + std::to_string(type) : std::string()));
    }
    else if (cmd == "fight") Fight();
    else if (cmd == "targetable") Targetable(arg);
    else if (cmd == "invulnerable" || cmd == "min1") Protect(arg, cmd == "invulnerable");
    else if (cmd == "possess") Possess(arg);
    else if (cmd == "handback") HandBack();
    else if (cmd == "leader") Leader(arg);
    else if (cmd == "aiinfo") AIInfo(arg);
    else if (cmd == "aipause" || cmd == "aiunpause" || cmd == "aiswap" || cmd == "airestore") AIControl(arg, cmd);
    else if (cmd == "watchpawn") WatchPawn(arg);
    else if (cmd == "findname") {
        FNameRaw n{};
        const bool ok = eb.FindName(arg.c_str(), n);
        Log("Probe: findname '" + arg + "': " + (ok ? "index " + std::to_string(n.Index) + " (chunk " + std::to_string(n.Index >> 29) + ") -> '" +
            eb.FNameToString(n) + "'" : std::string("not found")));
    }
    else if (cmd == "aioff" || cmd == "aion") SetAI(arg, cmd == "aion");
    else if (cmd == "storm") {   // v0.21.32 (the 17 Nov D12: the sprint T-pose; the relay can't hold Use and W together): `storm <s>` holds our
        // controller's bWantsToStorm for s seconds (default 4; hold W with the relay meanwhile); logs the pawn's storm state as it changes
        const double secs = arg.empty() ? 4.0 : std::atof(arg.c_str());
        m_stormUntilMs = EngineBridge::NowMs() + 1000.0 * std::max(0.5, std::min(secs, 30.0));
        Log("Probe: storm: bWantsToStorm held for " + std::to_string(secs) + " s (hold the move key)");
    }
    else if (cmd == "nopause") {
        m_noPause = Lower(arg) != "off";
        m_noPauseCleared = 0;
        Log(std::string("Probe: nopause ") + (m_noPause ? "on: bPlayersOnly and the focus-loss pause are cleared every tick" : "off"));
    }
    else if (cmd == "powers") Powers(arg);
    else if (cmd == "cast") Cast(arg);
    else if (cmd == "plot" && Lower(arg) == "scan") PlotScan();
    else if (cmd == "plot") Plot(std::atoi(arg.c_str()));
    else if (cmd == "keybinds") Keybinds(arg);
    else if (cmd == "gear" || cmd == "mods") {   // v0.20.49: the squad menu's Gear and Mods on a pawn (SquadMenuLE1.cpp)
        const size_t sp = arg.find(' ');
        APawn* p = FindPawn(arg.substr(0, sp));
        const std::string rest = sp == std::string::npos ? std::string() : arg.substr(sp + 1);
        if (!p) Log("Probe: " + cmd + " <tag|name|player> [set ...]: no pawn '" + arg.substr(0, sp) + "'");
        else if (cmd == "gear") PortGame::ProbeGearLE1(p, rest);
        else PortGame::ProbeModsLE1(p, rest);
    }
    else if (cmd == "bodymove") {   // v0.20.48 (F2): how a moved hub body's speed reaches its anim tree (EngineBridgeGame.cpp)
        extern int g_le1BodyMoveBits;
        if (!arg.empty()) g_le1BodyMoveBits = std::atoi(arg.c_str());
        Log("Probe: bodymove " + std::to_string(g_le1BodyMoveBits) + " (1 desired max speed, 2 start snapshot, 4 acceleration 1500, "
            "8 acceleration 0, 16 PHYS_Walking at each move, 32 move start time counted, 64 moving through dips < 300 ms, 128 desired max speed = speed / GroundSpeed, 256 start snapshot = speed, 512 PHYS_None while moving, 2048 log what the tick left, 4096 a copy's DesiredRotation and AI controller yaw = the yaw we set, 8192 a copy's aim direction = the yaw we set, 16384 a copy's CombatTwitches held on idle, 32768 a copy's BlendByAim nodes held on yaw 0)");
    }
    else if (cmd == "talentpoints") TalentPoints(arg);   // v0.20.0 (Track 3 item 10)
    else if (cmd == "quit") {
        Log("Probe: quit: console command 'exit'");
        eb.ExecuteConsoleCommand(L"exit");
    }
    else Log("Probe (ME1): unknown command '" + cmd + "' (try help)");
}

void Stage1Probe::Tick() {
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    ShepHoldTick(now);   // v0.21.210
    HudSwapTick(now);    // v0.21.217
    if (m_stormUntilMs > 0) {   // v0.21.32: probe storm
        UObject* pc = eb.PC();
        APawn* me = eb.PlayerPawn();
        const bool on = now < m_stormUntilMs;
        if (pc && eb.IsA(pc, "BioPlayerController")) {
            Field<uint8_t>(pc, BioPC_WantsToStorm) = on ? 1 : 0;
            const bool storming = (Field<uint32_t>(pc, BioPC_Flags0BB0) & 0x2u) != 0;   // bStorming
            if (storming != m_stormWas) {
                m_stormWas = storming;
                char b[160];
                snprintf(b, sizeof b, "Probe: storm: %s %s (speed %.0f u/s)", me ? eb.NameWithNumber(me).c_str() : "no pawn", storming ? "storms" : "stops storming",
                         me ? eb.Velocity(me).Size2D() : 0.0f);
                Log(b);
            }
        }
        if (!on) { m_stormUntilMs = 0; Log("Probe: storm done (bWantsToStorm 0)"); }
    }
    if (m_fireUntilMs > 0) {   // v0.20.26: hold the fire input
        UObject* pc = eb.PC();
        APawn* me = eb.PlayerPawn();
        if (!pc || !me) { m_fireUntilMs = 0; Log("Probe: fire: stopped (no player pawn or controller)"); }
        else if (now >= m_fireUntilMs) {
            Field<uint8_t>(pc, Controller_bFire) = 0;
            m_fireUntilMs = 0;
            Log("Probe: fire: done (at the end: " + PortGame::FireStateLE1(me) + ")");
        } else {
            Field<uint8_t>(pc, Controller_bFire) = 1;
            if (!m_fireMidLogged && now >= m_fireStartMs + 1000.0) { m_fireMidLogged = true; Log("Probe: fire: 1 s in: " + PortGame::FireStateLE1(me)); }
        }
    }
    if (m_shepCopy) ShepCopyTick(now);
    CoverLE1::Tick();   // v0.20.61
    if (m_walkUntilMs > 0) WalkTick(now);
    if (m_makoAimUntilMs > 0 || m_makoFireUntilMs > 0 || (m_makoGod && MakoVehicle(nullptr))) MakoTick(now);   // v0.20.105 (D2); v0.21.38: god
    if (m_animUntilMs > 0) AnimWatchTick(now);
    if (m_faceUntilMs > 0) {   // v0.20.25: keep facing the target
        if (now >= m_faceUntilMs || eb.WorldEpoch() != m_faceEpoch || !FaceOnce(false)) {
            Log(std::string("Probe: face: ") + (now >= m_faceUntilMs ? "done" : "stopped (the target or our pawn is gone)"));
            m_faceUntilMs = 0;
            m_faceTarget = nullptr;
        }
    }
    if (m_gotoWatchUntilMs > 0) {   // v0.20.18: the goto's fall guard
        APawn* me = eb.PlayerPawn();
        if (now >= m_gotoWatchUntilMs || eb.WorldEpoch() != m_gotoEpoch || !me || me != (m_gotoBack.empty() ? nullptr : m_gotoBack[0].first)) {
            if (now >= m_gotoWatchUntilMs && me && eb.WorldEpoch() == m_gotoEpoch) {   // 000544: where did he end up?
                const FVector at = eb.Location(me);
                char b[200];
                snprintf(b, sizeof(b), "Probe: goto: 30 s on, Shepard is at (%.0f, %.0f, %.0f): %.0f units from the spot, %.0f %s it",
                         at.X, at.Y, at.Z, (at - m_gotoDest).Size(), std::fabs(at.Z - m_gotoDest.Z), at.Z < m_gotoDest.Z ? "below" : "above");
                Log(b);
            }
            m_gotoWatchUntilMs = 0;
        } else if (eb.Location(me).Z < m_gotoDest.Z - 1500.0f) {
            m_gotoWatchUntilMs = 0;
            char b[200];
            snprintf(b, sizeof(b), "Probe: goto: Shepard is falling (%.0f units below the spot: no floor there, its level's collision isn't loaded); the party is put back where it was",
                     m_gotoDest.Z - eb.Location(me).Z);
            Log(b);
            int back = 0;
            for (auto& pb : m_gotoBack) {
                if (!pb.first || !eb.IsLiveObject(pb.first) || eb.IsPendingKill(pb.first)) continue;
                Field<FVector>(pb.first, Actor_Velocity) = FVector(0, 0, 0);
                if (MoveTo(pb.first, pb.second)) ++back;
            }
            Log("Probe: goto: " + std::to_string(back) + " of " + std::to_string(m_gotoBack.size()) + " put back");
        }
    }
    if (m_threadsUntilMs > 0) {
        ++m_threadsTicks;
        if (now >= m_threadsUntilMs) {
            const double s = (now - m_threadsStartMs) / 1000.0;
            char b[160];
            snprintf(b, sizeof(b), "Probe: threads: %llu ticks in %.1f s = %.1f per second on tid %lu", static_cast<unsigned long long>(m_threadsTicks),
                     s, m_threadsTicks / s, GetCurrentThreadId());
            Log(b);
            m_threadsUntilMs = 0;
        }
    }
    if (m_loadCheckAtMs > 0 && now >= m_loadCheckAtMs) {
        m_loadCheckAtMs = 0;
        Log("Probe: loadrecent " + m_loadCheckWhat + ": " + (eb.WorldEpoch() == m_loadCheckEpoch ? "no new world 20 s later (ignored?)"
                                                                                                : "a new world started (map " + eb.MapName() + ")"));
    }
    UObject* wi = eb.WorldInfo();
    if (m_noPause && wi) {                     // v0.16.5: what a co-op host would do in LE1
        uint32_t& f = Field<uint32_t>(wi, WorldInfo_Flags790);
        const bool focus = eb.IsA(wi, "BioWorldInfo") && (Field<uint32_t>(wi, BioWorldInfo_FlagsC88) & BioWorldInfo_bPausedByFocusLoss);
        if ((f & (WorldInfo_bPlayersOnly | WorldInfo_bPlayersOnlyPending)) || focus) {
            f &= ~(WorldInfo_bPlayersOnly | WorldInfo_bPlayersOnlyPending);
            if (focus) Field<uint32_t>(wi, BioWorldInfo_FlagsC88) &= ~BioWorldInfo_bPausedByFocusLoss;
            if (m_noPauseCleared++ % 300 == 0)
                Log("Probe: nopause: cleared a pause (" + std::to_string(m_noPauseCleared) + " ticks so far; game mode " +
                    std::to_string(eb.CurrentGameMode()) + (focus ? ", focus loss" : "") + ")");
        }
    }
    if (m_watchUntilMs > 0 && now >= m_watchUntilMs) {
        m_watchUntilMs = 0;
        if (m_watchPawn && eb.WorldEpoch() == m_watchEpoch && !eb.IsPendingKill(m_watchPawn)) {
            APawn* me = eb.PlayerPawn();
            const FVector to = eb.Location(m_watchPawn);
            char b[200];
            snprintf(b, sizeof(b), "Probe: watchpawn %s: moved %.0f units; Shepard moved %.0f; now %.0f units from Shepard",
                     eb.NameWithNumber(m_watchPawn).c_str(), (to - m_watchFrom).Size(), me ? (eb.Location(me) - m_watchShepFrom).Size() : -1.0f,
                     me ? (to - eb.Location(me)).Size() : -1.0f);
            Log(b);
        }
    }
    if (m_replyCheckAtMs > 0 && now >= m_replyCheckAtMs) { m_replyCheckAtMs = 0; ConvInfo(); }   // v0.19.11
    if (m_castCheckAtMs > 0 && now >= m_castCheckAtMs) {
        m_castCheckAtMs = 0;
        UObject* beh = (m_castPawn && !eb.IsPendingKill(m_castPawn)) ? BehaviorOf(m_castPawn) : nullptr;
        UObject* tgt = beh ? Field<UObject*>(beh, Behavior_CurrentTarget) : nullptr;
        Log("Probe: cast: 1.5 s later cooldown " + std::to_string(m_castPower ? Field<float>(m_castPower, Power_CooldownRemaining) : -1.0f) +
            " (> 0 means the power fired); caster state " + (m_castPawn ? StateOf(eb.ControllerOf(m_castPawn)) : std::string("-")) +
            ", current target " + (tgt ? eb.NameWithNumber(tgt) : std::string("none")));
    }
    if (m_convWatch && wi && eb.IsA(wi, "BioWorldInfo")) {   // v0.16.8
        UObject* conv = Field<UObject*>(wi, BioWorldInfo_CurrentConversation);
        const int32_t e = conv ? Field<int32_t>(conv, Conversation_CurrentEntry) : -99;
        const int32_t sel = conv ? Field<int32_t>(conv, Conversation_SelectedReply) : -99;
        const int32_t dl = conv ? Field<int32_t>(conv, Conversation_DelayedReplyChoice) : -99;
        if (conv != m_lastConv || e != m_lastEntry || sel != m_lastSelected || dl != m_lastDelayed) {
            if (conv) ConvInfo();
            else Log("Probe: convwatch: conversation ended (m_oCurrentConversation None)");
            m_lastConv = conv; m_lastEntry = e; m_lastSelected = sel; m_lastDelayed = dl;
        }
    }
    if (m_pauseWatch && wi) {
        const uint32_t f = Field<uint32_t>(wi, WorldInfo_Flags790);
        const bool bioWi = eb.IsA(wi, "BioWorldInfo");
        const int state = ((f & WorldInfo_bPlayersOnly) ? 1 : 0) | ((f & WorldInfo_bPlayersOnlyPending) ? 2 : 0) |
                          ((bioWi && (Field<uint32_t>(wi, BioWorldInfo_FlagsC88) & BioWorldInfo_bPausedByFocusLoss)) ? 4 : 0) |
                          (Field<UObject*>(wi, WorldInfo_Pauser) ? 8 : 0);
        if (state != m_lastPause) {
            const int m = eb.CurrentGameMode();
            Log(std::string("Probe: pausewatch: bPlayersOnly ") + ((state & 1) ? "1" : "0") + ", pending " + ((state & 2) ? "1" : "0") +
                ", pausedByFocusLoss " + ((state & 4) ? "1" : "0") + ", Pauser " + ((state & 8) ? "set" : "none") + "; game mode " +
                std::to_string(m) + " (" + ModeName(m) + ")");
            m_lastPause = state;
        }
    }
}

} // namespace ME3Coop
