#include "Stage1Probe.hpp"
#include "FocusSound.hpp"
#include "MedigelLE2.hpp"
#include "HudWatchLE2.hpp"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cctype>
#include <cwctype>
#include <sstream>
#include <vector>

#include "Core/GameInfo.hpp"
#include "Core/Log.hpp"
#include "GameState.hpp"
#include "PowerWheelRoute.hpp"
#include "StoreCredits.hpp"
#include "Backport.hpp"
#include "HeavyLE2.hpp"
#include "HammerLE2.hpp"
#include "ClientDeathLE2.hpp"
#include "JokerWatchLE2.hpp"
namespace ME3Coop { namespace PortGame { void AiFireProbe(const std::string& arg); void FlyHostProbe(const std::string& arg); void StormProbe(const std::string& arg); void MeleeProbe(); } }
namespace ME3Coop { namespace PortGame { void AiFireProbe(const std::string& arg); void FlyHostProbe(const std::string& arg); void StormProbe(const std::string& arg); void MeleeTryProbe(const std::string& arg); } }
namespace ME3Coop { namespace PortGame { void TurnWatchProbe(const std::string& arg); void TurnViewProbe(const std::string& arg); void PlayedLockProbe(const std::string& arg); } }   // v0.21.325 (EngineBridgeGame.cpp)
#include "CoverLE2.hpp"
#include "Network/NetManager.hpp"
#include "PortRanks.hpp"
#include "PortGame.hpp"
#include "PortSquad.hpp"

namespace ME3Coop {
extern bool g_followForcedSpawners;   // PortScenes.cpp (v0.21.264)
extern bool g_holdEnemySpawners;      // PortScenes.cpp, v0.21.267
extern bool g_scenePace;              // PortScenes.cpp, v0.21.270
extern bool g_sceneOwnCam;
extern bool g_lendGuard;              // PortBorrow.cpp, v0.21.274
extern bool g_joinSpawn;              // PortCensus.cpp, v0.21.269
namespace PortGame { extern bool g_le2TouchRun; }   // PortGameLE2.cpp (v0.21.262)
void PortSquadMenuProbe(const std::string& line);   // v0.21.13: src/Game/Port/PortUI.cpp

using namespace Sdk;

Stage1Probe& Stage1Probe::Get() {
    static Stage1Probe instance;
    return instance;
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

// LE2 game modes (SdkLayout.hpp; unverified until this probe's log confirms them).
static const char* ModeName(int m) {
    static const char* k[] = { "Default", "PowerWheel", "WeaponWheel", "Command", "Vehicle", "Conversation", "Cinematic",
                               "GUI", "Movie", "Galaxy", "Orbital", "Photo", "Cheat" };
    return (m >= 0 && m < 13) ? k[m] : "?";
}

// ---------------------------------------------------------------------------------------------------------------
// Byte patterns (LExSDKv2 Init.hpp, LE2 block): scanned in the exe's executable sections only.
// ---------------------------------------------------------------------------------------------------------------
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

// Every match of the pattern in the main module's executable sections (at most `limit`).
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

// A 7-byte RIP-relative MOV/LEA (48 8B 05 / 4C 8D 25 disp32): the address it refers to.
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
    // GEngine (an SFXEngine in LE2) vs. the GObjects scan.
    const auto ge = ScanExe("48 8B 05 ?? ?? ?? ?? 83 A0 ?? ?? ?? ?? DF");
    UObject* viaPattern = ge.empty() ? nullptr : *reinterpret_cast<UObject**>(RipTarget(ge[0]));
    UObject* viaScan = eb.SfxEngine();
    Log("Probe: globals: GEngine via pattern " + (viaPattern ? eb.FullPath(viaPattern) + " (" + eb.Name(eb.ClassOf(viaPattern)) + ")" : std::string("none")) +
        ", SFXEngine via GObjects " + (viaScan ? eb.FullPath(viaScan) : std::string("none")) +
        (viaPattern && viaPattern == viaScan ? " (same object)" : ""));
    // ProcessEvent: the vtable slot vs. the post-hook pattern (match - 5 = function start).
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
    if (want == "shepard") {                      // v0.16.8: Shepard even while the PlayerController drives a squadmate
        for (APawn* p : eb.CollectPawns()) if (eb.IsA(p, "SFXPawn_Player")) return p;
        return nullptr;
    }
    if (want == "hench") {                       // the first squadmate pawn here (the automated run doesn't know the squad)
        UClass* hench = eb.FindClass("SFXPawn_Henchman");
        for (APawn* p : eb.CollectPawns()) if (eb.IsA(p, hench)) return p;
        return nullptr;
    }
    for (APawn* p : eb.CollectPawns())
        if (want.find('.') != std::string::npos ? Lower(eb.FullPath(p, 6)) == want   // v0.21.288: a full path, as BioD_Nor_CR3.TheWorld.PersistentLevel.BioPawn_4
                                                 : Lower(eb.FNameToString(eb.TagOf(p))) == want || Lower(eb.NameWithNumber(p)) == want) return p;
    return nullptr;
}

void Stage1Probe::Teleport(float dist) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = eb.PlayerPawn();
    if (!me) { Log("Probe: tp: no player pawn"); return; }
    const FVector from = eb.Location(me);
    const double yaw0 = eb.Rotation(me).Yaw * 3.14159265358979 / 32768.0;
    // v0.19.13 (Cowork's WORKLIST_0400 Q2): SetLocation refuses a spot inside geometry (Tuchanka: moved 0 twice). Try the
    // facing direction first, then the other three, shorter distances and 150 units up (the pawn then falls to the floor).
    Parms::SetLocation p{};
    bool called = false;
    int tries = 0;
    FVector to = from;
    float used = 0;
    for (float scale : { 1.0f, 0.8f, 0.6f, 0.4f, 0.25f }) {
        for (float dz : { 0.0f, 150.0f, 400.0f }) {
            for (int turn = 0; turn < 4; ++turn) {
                const double yaw = yaw0 + turn * 3.14159265358979 / 2.0;
                const float d = dist * scale;
                p = Parms::SetLocation{};
                p.NewLocation = { from.X + static_cast<float>(std::cos(yaw) * d), from.Y + static_cast<float>(std::sin(yaw) * d), from.Z + dz };
                called = eb.Call(me, "SetLocation", "Actor", &p);
                ++tries;
                to = eb.Location(me);
                used = d;
                if ((to - from).Size() > 50.0f) goto done;
            }
        }
    }
done:
    char b[260];
    snprintf(b, sizeof(b), "Probe: tp %.0f: called %d, returned %u, moved %.0f units (%.0f,%.0f,%.0f -> %.0f,%.0f,%.0f; try %d, %.0f units asked)", dist, called ? 1 : 0,
             p.ReturnValue, (to - from).Size(), from.X, from.Y, from.Z, to.X, to.Y, to.Z, tries, used);
    Log(b);
}

// Squad: m_playerSquad's Members (stride checked: 0x40 or the SDK's 0x3C), then every henchman-class pawn.
void Stage1Probe::DumpSquad() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    UObject* squad = (wi && eb.IsA(wi, "BioWorldInfo")) ? Field<UObject*>(wi, BioWorldInfo_PlayerSquad) : nullptr;
    UClass* pawnClass = eb.FindClass("Pawn");
    Log("Probe: dumpsquad: m_playerSquad " + (squad ? eb.FullPath(squad) + " (" + eb.Name(eb.ClassOf(squad)) + ")" : std::string("none")));
    if (squad && eb.IsA(squad, "BioBaseSquad")) {
        auto& members = Field<TArray<uint8_t>>(squad, BioBaseSquad_Members);
        if (members.Data && members.Count > 0 && members.Count <= 16) {
            for (size_t stride : { size_t(0x40), MemberData_Size }) {
                bool allPawns = true;
                for (int i = 0; i < members.Count && allPawns; ++i) {
                    UObject* m = *reinterpret_cast<UObject**>(members.Data + i * stride + MemberData_SquadMember);
                    allPawns = m && IsValidReadPtr(m, 0x60) && eb.IsA(m, pawnClass);
                }
                Log("Probe: dumpsquad: " + std::to_string(members.Count) + " members with stride " + Hex(stride) + ": " +
                    (allPawns ? "all pawns" : "NOT all pawns"));
                if (!allPawns) continue;
                for (int i = 0; i < members.Count; ++i) {
                    UObject* m = *reinterpret_cast<UObject**>(members.Data + i * stride + MemberData_SquadMember);
                    Log("Probe: dumpsquad:   member " + std::to_string(i) + ": " + eb.NameWithNumber(m) + " tag " + eb.FNameToString(eb.TagOf(m)));
                }
                break;
            }
        } else {
            Log("Probe: dumpsquad: Members count " + std::to_string(members.Count) + " (empty or unreadable)");
        }
    }
    UClass* hench = eb.FindClass("SFXPawn_Henchman");
    for (APawn* p : eb.CollectPawns()) {
        if (!eb.IsA(p, hench) && p != eb.PlayerPawn()) continue;
        const FNameRaw tag = eb.TagOf(p);
        UObject* arch = Field<UObject*>(p, Object_ObjectArchetype);
        AController* c = eb.ControllerOf(p);
        char raw[64];
        snprintf(raw, sizeof(raw), "(name index %u, number %d)", tag.Index, tag.Number);
        std::string line = "Probe: dumpsquad: pawn " + eb.FullPath(p) + " class " + eb.Name(eb.ClassOf(p)) + " tag '" +
                           eb.FNameToString(tag) + "' " + raw + " archetype " + (arch ? eb.FullPath(arch, 12) : std::string("None")) +
                           " ctrl " + (c ? eb.Name(eb.ClassOf(c)) : "None");
        if (c && eb.IsA(c, "SFXAI_NativeBase")) line += " aiFlags " + std::to_string(Field<int32_t>(c, SFXAI_EnabledFlags));
        UObject* sq = eb.IsA(p, "BioPawn") ? Field<UObject*>(p, BioPawn_Squad) : nullptr;
        line += std::string(" squad ") + (sq ? eb.NameWithNumber(sq) : "None");
        // v0.21.132 (me2-qa 003169, Jack's loyalty: the host took Jacob's line where the client took Miranda's; the lines' conditional
        // is BioAutoConditionals.F60 = GetLocalBoolVariable(BIO_LVOT_SPEAKER, 'InPlayerParty'), i.e. Engine Pawn.InPlayerParty, a final
        // native, on the speaker): what the game says here for each squad pawn
        Parms::BoolReturn party{};
        const bool asked = eb.Call(p, "InPlayerParty", "Pawn", &party);
        line += std::string(" InPlayerParty ") + (asked ? (party.ReturnValue ? "yes" : "no") : "(call failed)");
        Log(line);
    }
}

void Stage1Probe::Streaming(const std::string& filter) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    if (!wi) { Log("Probe: streaming: no world"); return; }
    auto& levels = Field<TArray<UObject*>>(wi, WorldInfo_StreamingLevels);
    // v0.21.28 (automation item 3, me2-qa 001878-001880: 031224's ChapterSave keeps BioD_BlbGtl_103HubRoom1 loaded but hidden, so
    // goto found nothing there): `streaming show|hide|load <level>` asks for it through PlayerController.ClientUpdateLevelStreamingStatus
    // (as PortGameLE2's held levels do) and logs `Probe: streaming: <level> is visible|hidden|loaded` when it gets there (60 s at most).
    // Only this screen: run it on each copy. The level's own Kismet (LevelLoaded, visibility events) runs as the game's would.
    {
        std::istringstream in(filter);
        std::string verb, name, opt;
        in >> verb >> name >> opt;
        const std::string v = Lower(verb);
        if (v == "keep" && Lower(name) == "off") {   // v0.21.30
            Log("Probe: streaming keep off: " + std::to_string(m_keptLevels.size()) + " level(s) no longer held shown");
            m_keptLevels.clear();
            return;
        }
        if (v == "show" || v == "hide" || v == "load") {
            UObject* target = nullptr;
            for (int j = 0; !name.empty() && levels.Data && j < std::min(levels.Count, 1024); ++j)
                if (levels.Data[j] && _stricmp(eb.FNameToString(Field<FNameRaw>(levels.Data[j], LevelStreaming_PackageName)).c_str(), name.c_str()) == 0) target = levels.Data[j];
            if (!target || !eb.PC()) { Log("Probe: streaming " + v + " <level>: " + (target ? std::string("no player controller") : "no streaming level '" + name + "' in this world (see `streaming <filter>`)")); return; }
            Parms::UpdateLevelStreaming u{ Field<FNameRaw>(target, LevelStreaming_PackageName), 1u, v == "show" ? 1u : 0u, 0u };
            const bool ok = eb.Call(eb.PC(), "ClientUpdateLevelStreamingStatus", "PlayerController", &u);
            m_streamWait = ok ? target : nullptr;
            m_streamWaitName = eb.FNameToString(Field<FNameRaw>(target, LevelStreaming_PackageName));
            m_streamWaitShow = v == "show";
            m_streamWaitUntilMs = EngineBridge::NowMs() + 60000.0;
            m_streamWaitEpoch = eb.WorldEpoch();
            // v0.21.30: `keep` holds it shown; hide/load drop it from the kept list
            m_keptLevels.erase(std::remove_if(m_keptLevels.begin(), m_keptLevels.end(), [&](const KeptLevel& k) { return k.ls == target; }), m_keptLevels.end());
            const bool keep = ok && v == "show" && Lower(opt) == "keep";
            if (keep) {
                if (m_keptEpoch != eb.WorldEpoch()) { m_keptLevels.clear(); m_keptEpoch = eb.WorldEpoch(); }
                m_keptLevels.push_back(KeptLevel{ target, m_streamWaitName, 0 });
            }
            Log("Probe: streaming " + v + " " + m_streamWaitName + ": " + (ok ? "asked" : "FAILED") + (keep ? "; kept shown until `streaming hide` or a new world" : ""));
            return;
        }
    }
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
    Log("Probe: streaming: " + std::to_string(levels.Count) + " levels on " + eb.MapName() + ", " + std::to_string(loaded) +
        " loaded, " + std::to_string(visible) + " visible");
}

void Stage1Probe::Health(const std::string& tag) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* p = FindPawn(tag);
    if (!p || !eb.IsA(p, "BioPawn")) { Log("Probe: hp " + tag + ": no such BioPawn"); return; }
    Parms::FloatReturn h{ -1 }, mh{ -1 }, sh{ -1 };
    eb.Call(p, "GetCurrentHealth", "BioPawn", &h);
    eb.Call(p, "GetMaxHealth", "BioPawn", &mh);
    eb.Call(p, "GetCurrentShields", "BioPawn", &sh);
    float field = -1;
    auto& modules = Field<TArray<UObject*>>(p, Actor_Modules);
    std::string mods;
    for (int i = 0; modules.Data && i < modules.Count && i < 32; ++i) {
        UObject* m = modules.Data[i];
        if (!m) continue;
        mods += std::string(mods.empty() ? "" : ",") + eb.Name(eb.ClassOf(m));
        if (eb.IsA(m, "SFXModule_Damage")) field = Field<float>(m, ModuleDamage_CurrentHealth);
    }
    char b[200];
    snprintf(b, sizeof(b), "events health %.1f / max %.1f, shields %.1f; SFXModule_Damage.CurrentHealth field %.1f; bIsDead %d",
             h.ReturnValue, mh.ReturnValue, sh.ReturnValue, field, (Field<uint32_t>(p, BioPawn_FlagsA94) & BioPawn_bIsDead) ? 1 : 0);
    Log("Probe: hp " + eb.NameWithNumber(p) + ": " + b + "; modules [" + mods + "]");
}

void Stage1Probe::SetAI(const std::string& tag, bool enable) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* p = FindPawn(tag);
    AController* c = p ? eb.ControllerOf(p) : nullptr;
    if (!c || !eb.IsA(c, "SFXAI_NativeBase")) { Log("Probe: ai " + tag + ": no pawn with an SFXAI_NativeBase controller"); return; }
    const int32_t before = Field<int32_t>(c, SFXAI_EnabledFlags);
    Parms::EnableAI e{ enable ? 1u : 0u, AIRequester_Coop, 0 };
    const bool called = eb.Call(c, "EnableAI", "SFXAI_NativeBase", &e);
    Log("Probe: ai " + std::string(enable ? "on " : "off ") + eb.NameWithNumber(p) + " (" + eb.Name(eb.ClassOf(c)) + "): called " +
        std::to_string(called) + ", returned " + std::to_string(e.ReturnValue) + ", m_nEnabledFlags " + std::to_string(before) + " -> " +
        std::to_string(Field<int32_t>(c, SFXAI_EnabledFlags)) + ", state " + eb.FNameToString([&] {
            Parms::NameReturn n{};
            eb.Call(c, "GetStateName", "Object", &n);
            return n.ReturnValue;
        }()));
}

void Stage1Probe::ConvInfo() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    UObject* conv = (wi && eb.IsA(wi, "BioWorldInfo")) ? Field<UObject*>(wi, BioWorldInfo_CurrentConversation) : nullptr;
    if (!conv) { Log("Probe: convinfo: no current conversation (m_oCurrentConversation None)"); return; }
    auto& idx = Field<TArray<int32_t>>(conv, Conversation_ReplyIndices);
    std::string replies;
    for (int i = 0; idx.Data && i < idx.Count && i < 12; ++i) replies += (i ? "," : "") + std::to_string(idx.Data[i]);
    // v0.16.8 (E4): the whole m_tInterruptInfo (FBioInterruptReplyInfo: reply list index, window start/remaining,
    // bEnabled 1 / bActivated 2, type), since InterruptRenegade fires on a normal wheel pick too.
    const uint8_t* ii = reinterpret_cast<const uint8_t*>(conv) + Conversation_InterruptInfo;
    char b[320];
    snprintf(b, sizeof(b), "resref %d, entry %d, selected %d, reply %d, ended %d, interrupt [reply %d, start %.1f, window %.1f, "
             "enabled %u, activated %u, type %u]; reply indices [%s]",
             Field<int32_t>(conv, Conversation_ResRefID), Field<int32_t>(conv, Conversation_CurrentEntry),
             Field<int32_t>(conv, Conversation_SelectedReply), Field<int32_t>(conv, Conversation_CurrentReply),
             (Field<uint32_t>(conv, Conversation_Flags38C) & Conversation_bConversationEnded) ? 1 : 0,
             *reinterpret_cast<const int32_t*>(ii), *reinterpret_cast<const float*>(ii + 4), *reinterpret_cast<const float*>(ii + 8),
             *reinterpret_cast<const uint32_t*>(ii + 0x0C) & 1u, (*reinterpret_cast<const uint32_t*>(ii + 0x0C) >> 1) & 1u,
             static_cast<unsigned>(ii[0x10]), replies.c_str());
    Log("Probe: convinfo " + eb.FullPath(conv) + " (" + eb.Name(eb.ClassOf(conv)) + "): " + b + "; game mode " +
        ModeName(eb.CurrentGameMode()));
    // v0.21.137 (JunCvL 003227: entry 3 on both screens, the host's subtitle 'Jacob:', the client's 'Miranda:'): who each screen's
    // game took as speaker, listener, owner and player, and the actor each speaker tag of the talk is cached to
    auto who = [&](UObject* a) -> std::string {
        if (!a) return "none";
        if (!eb.IsLiveObject(a)) return "(not live)";
        std::string s = std::string(eb.Name(a)) + " tag " + eb.FNameToString(eb.TagOf(static_cast<AActor*>(a)));
        if (APawn* pp = eb.PlayerPawn(); pp && a != pp && eb.IsA(a, "Actor"))
            s += " " + std::to_string(static_cast<int>((eb.Location(static_cast<APawn*>(a)) - eb.Location(pp)).Size())) + " from us";
        return s;
    };
    std::string sp = "speaker " + who(Field<UObject*>(conv, Conversation_Speaker)) + "; listener " + who(Field<UObject*>(conv, Conversation_Listener)) +
                     "; owner " + who(Field<UObject*>(conv, Conversation_Owner)) + "; player " + who(Field<UObject*>(conv, Conversation_Player)) + "; tags:";
    auto& list = Field<TArray<uint8_t>>(conv, Conversation_SpeakerList);
    for (int i = 0; list.Data && i < list.Count && i < 16; ++i) {
        const uint8_t* e = list.Data + static_cast<size_t>(i) * DialogSpeaker_Size;
        sp += " [" + std::to_string(i) + "] " + eb.FNameToString(*reinterpret_cast<const FNameRaw*>(e)) + " = " +
              who(*reinterpret_cast<UObject* const*>(e + DialogSpeaker_Actor)) + ";";
    }
    auto& extra = Field<TArray<UObject*>>(conv, Conversation_ExtraParticipants);
    sp += " extra participants " + std::to_string(extra.Data ? extra.Count : 0);
    for (int i = 0; extra.Data && i < extra.Count && i < 8; ++i) sp += std::string(i ? ", " : ": ") + who(extra.Data[i]);
    Log("Probe: convinfo speakers: " + sp);
}

void Stage1Probe::SaveInfo() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* engine = eb.SfxEngine();
    Log("Probe: saveinfo: SFXEngine " + (engine ? eb.FullPath(engine) : std::string("none")) + ", current save '" +
        eb.CurrentSaveFilename() + "', map " + eb.MapName());
}

// ---- v0.21.97 (me2-qa A4, DECISIONS 80a489e5: tests may make new saves; new slots only) -------------------------------
static std::string Narrow(const std::wstring& w);

// v0.21.98: the files of a career's folder (name, size, write time), and which of them changed since.
static std::vector<Stage1Probe::SaveStamp> SnapFolder(const std::wstring& dir, int* maxIndex);
static std::string FolderChanges(const std::wstring& dir, const std::vector<Stage1Probe::SaveStamp>& before) {
    std::string changed;
    for (const Stage1Probe::SaveStamp& s : before) {
        WIN32_FILE_ATTRIBUTE_DATA a{};
        if (!GetFileAttributesExW((dir + L"\\" + s.name).c_str(), GetFileExInfoStandard, &a)) { changed += " " + Narrow(s.name) + " gone;"; continue; }
        const uint64_t size = (static_cast<uint64_t>(a.nFileSizeHigh) << 32) | a.nFileSizeLow;
        const uint64_t written = (static_cast<uint64_t>(a.ftLastWriteTime.dwHighDateTime) << 32) | a.ftLastWriteTime.dwLowDateTime;
        if (size != s.size || written != s.written) changed += " " + Narrow(s.name) + " rewritten;";
    }
    for (const Stage1Probe::SaveStamp& s : SnapFolder(dir, nullptr)) {
        bool known = false;
        for (const Stage1Probe::SaveStamp& o : before) if (_wcsicmp(o.name.c_str(), s.name.c_str()) == 0) { known = true; break; }
        if (!known) changed += " " + Narrow(s.name) + " new;";
    }
    return changed;
}

// The current career's folder (SFXEngine.GetCurrentSaveDescriptor), or empty.
static std::wstring CurrentCareerDir(std::string& career) {
    EngineBridge& eb = EngineBridge::Get();
    career.clear();
    UObject* engine = eb.SfxEngine();
    Parms::GetCurrentSaveDescriptor d{};
    if (!engine || !eb.Call(engine, "GetCurrentSaveDescriptor", "SFXEngine", &d)) return {};
    career = EngineBridge::FStringToUtf8(d.ReturnValue.Career);
    if (career.empty()) return {};
    for (char c : career) if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-')) { career.clear(); return {}; }
    const std::wstring root = SaveGameDirectoryW();
    if (root.empty()) return {};
    const std::wstring dir = root + L"\\" + std::wstring(career.begin(), career.end());
    const DWORD attr = GetFileAttributesW(dir.c_str());
    return (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) ? dir : std::wstring();
}

// open <map>: the console's 'open' (a default Shepard, no plot state); logs the world it settles on.
// v0.21.98 (me2-qa 002673: the open rewrote the career's ChapterSave): first copies the career's AutoSave/QuickSave/ChapterSave to
// Save\ME2_CoopBackups\<career>\<file>.<time>.open.bak (as PortSave backs up), then names every file of the career the open changed.
void Stage1Probe::OpenMap(const std::string& map) {
    EngineBridge& eb = EngineBridge::Get();
    bool ok = !map.empty() && map.size() <= 64;
    for (char c : map) if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_')) ok = false;
    if (!ok) { Log("Probe: open <map> (letters, digits and _ only), e.g. open BioP_N7Ruins"); return; }
    m_openFrom = eb.MapName();
    m_openDir = CurrentCareerDir(m_openCareer);
    m_openBefore.clear();
    m_openCompareAtMs = 0;
    if (!m_openDir.empty()) {
        m_openBefore = SnapFolder(m_openDir, nullptr);
        SYSTEMTIME st; GetLocalTime(&st);
        wchar_t stamp[32];
        swprintf(stamp, 32, L"%04u%02u%02u_%02u%02u%02u", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
        const std::wstring backupRoot = SaveGameDirectoryW() + L"_CoopBackups";
        const std::wstring backupDir = backupRoot + L"\\" + std::wstring(m_openCareer.begin(), m_openCareer.end());
        CreateDirectoryW(backupRoot.c_str(), nullptr);
        CreateDirectoryW(backupDir.c_str(), nullptr);
        std::string copied;
        for (const wchar_t* f : { L"AutoSave.pcsav", L"QuickSave.pcsav", L"ChapterSave.pcsav" }) {
            const std::wstring src = m_openDir + L"\\" + f;
            if (GetFileAttributesW(src.c_str()) == INVALID_FILE_ATTRIBUTES) continue;
            const std::wstring dst = backupDir + L"\\" + f + L"." + stamp + L".open.bak";
            copied += " " + Narrow(f) + (CopyFileW(src.c_str(), dst.c_str(), TRUE) ? "" : " (COPY FAILED)");
        }
        if (!copied.empty()) {
            Log("Probe: open: career " + m_openCareer + ": copied" + copied + " to " + Narrow(backupDir) + " (*." + Narrow(stamp) + ".open.bak)");
        }
    } else {
        Log("Probe: open: no current career folder; nothing backed up or watched");
    }
    const bool issued = eb.ExecuteConsoleCommand(L"open " + std::wstring(map.begin(), map.end()));
    Log("Probe: open " + map + (issued ? " issued" : " FAILED (no PlayerController?)") + " (from map " + m_openFrom + ")");
    if (!issued) return;
    m_openMap = map;
    m_openEpoch = eb.WorldEpoch();
    m_openUntilMs = EngineBridge::NowMs() + 60000.0;
}

static bool SaveSlotIndex(const std::wstring& name, int& index) {   // Save_0026.pcsav -> 26
    if (name.size() != 15) return false;
    std::wstring lower = name;
    for (wchar_t& c : lower) c = static_cast<wchar_t>(towlower(c));
    if (lower.compare(0, 5, L"save_") != 0 || lower.compare(9, 6, L".pcsav") != 0) return false;
    index = 0;
    for (int i = 5; i < 9; ++i) {
        if (lower[i] < L'0' || lower[i] > L'9') return false;
        index = index * 10 + (lower[i] - L'0');
    }
    return index > 0;
}

static std::string Narrow(const std::wstring& w) {
    std::string s;
    for (wchar_t c : w) s += (c < 128) ? static_cast<char>(c) : '?';
    return s;
}

static std::vector<Stage1Probe::SaveStamp> SnapFolder(const std::wstring& dir, int* maxIndex) {
    std::vector<Stage1Probe::SaveStamp> out;
    if (maxIndex) *maxIndex = 0;
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        Stage1Probe::SaveStamp s;
        s.name = fd.cFileName;
        s.size = (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
        s.written = (static_cast<uint64_t>(fd.ftLastWriteTime.dwHighDateTime) << 32) | fd.ftLastWriteTime.dwLowDateTime;
        out.push_back(s);
        int idx = 0;
        if (maxIndex && SaveSlotIndex(s.name, idx) && idx > *maxIndex) *maxIndex = idx;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return out;
}

// savenew: a manual save into the next free Save_NNNN of the current career, as the save menu does
// (bCanWriteSaveToStorage, then BioPlayerController.SaveGame(index)). It never names an existing file, and 10 s later it
// checks the new file exists and that no other file of the career's folder changed or went away.
void Stage1Probe::SaveNew(const std::string& arg) {
    EngineBridge& eb = EngineBridge::Get();
    if (m_saveCheckAtMs > 0) { Log("Probe: savenew: the last one is still being checked"); return; }
    UObject* engine = eb.SfxEngine();
    UObject* pc = eb.PC();
    if (!engine || !pc || !eb.IsA(pc, "BioPlayerController")) { Log("Probe: savenew refused: no SFXEngine or BioPlayerController"); return; }
    std::string reason;
    if (!eb.CanSave(&reason)) { Log("Probe: savenew refused: CanSave says no ('" + reason + "')"); return; }
    // v0.21.98 (me2-qa 002673: CanSave passed on Squad Selection, GUI mode 7, and the saves were 9493 bytes): normal play only
    const int mode = eb.CurrentGameMode();
    if (mode != 0 || !eb.PlayerPawn()) {
        Log(std::string("Probe: savenew refused: game mode ") + ModeName(mode) + (eb.PlayerPawn() ? "" : ", no player pawn") +
            " (saves only in normal play: pass the squad selection, scenes and menus first)");
        return;
    }
    Parms::GetCurrentSaveDescriptor d{};
    if (!eb.Call(engine, "GetCurrentSaveDescriptor", "SFXEngine", &d)) { Log("Probe: savenew refused: GetCurrentSaveDescriptor not found"); return; }
    const std::string career = EngineBridge::FStringToUtf8(d.ReturnValue.Career);
    if (career.empty()) { Log("Probe: savenew refused: no current career (load a save of the career first)"); return; }
    if (!arg.empty() && arg != career) {
        Log("Probe: savenew refused: the current career is '" + career + "', not '" + arg + "' (the game saves into the current one)");
        return;
    }
    for (char c : career) {
        if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-')) { Log("Probe: savenew refused: odd career name '" + career + "'"); return; }
    }
    const std::wstring root = SaveGameDirectoryW();
    if (root.empty()) { Log("Probe: savenew refused: no save folder"); return; }
    const std::wstring dir = root + L"\\" + std::wstring(career.begin(), career.end());
    const DWORD attr = GetFileAttributesW(dir.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY)) { Log("Probe: savenew refused: no folder " + Narrow(dir)); return; }

    int maxIndex = 0;
    std::vector<SaveStamp> before = SnapFolder(dir, &maxIndex);
    const int index = maxIndex + 1;
    if (index > 9999) { Log("Probe: savenew refused: no free slot after Save_9999"); return; }
    std::wstring name = std::to_wstring(index);
    name = L"Save_" + std::wstring(4 - name.size(), L'0') + name + L".pcsav";
    if (GetFileAttributesW((dir + L"\\" + name).c_str()) != INVALID_FILE_ATTRIBUTES) {
        Log("Probe: savenew refused: " + Narrow(name) + " already exists");   // never overwrite (can't happen: it is above the highest)
        return;
    }
    Field<uint32_t>(engine, SFXEngine_SaveFlags) |= SFXEngine_bCanWriteSaveToStorage;
    Parms::PCSaveGame p{};
    p.SaveIndex = index;
    const bool ok = eb.Call(pc, "SaveGame", "BioPlayerController", &p);
    Log("Probe: savenew: career " + career + ", " + Narrow(name) + " (the highest was Save_" + std::to_string(maxIndex) + ", " +
        std::to_string(before.size()) + " files in the folder), map " + eb.MapName() + ": BioPlayerController.SaveGame(" +
        std::to_string(index) + ") " + (ok ? "called" : "FAILED"));
    if (!ok) return;
    m_saveDir = dir;
    m_saveFile = name;
    m_saveCareer = career;
    m_saveBefore = std::move(before);
    m_saveCheckAtMs = EngineBridge::NowMs() + 10000.0;
}

void Stage1Probe::SaveNewCheck() {
    m_saveCheckAtMs = 0;
    std::string changed = FolderChanges(m_saveDir, m_saveBefore);   // v0.21.98: also new files, our own aside
    const std::string ours = " " + Narrow(m_saveFile) + " new;";
    const size_t at = changed.find(ours);
    if (at != std::string::npos) changed.erase(at, ours.size());
    WIN32_FILE_ATTRIBUTE_DATA a{};
    const bool wrote = GetFileAttributesExW((m_saveDir + L"\\" + m_saveFile).c_str(), GetFileExInfoStandard, &a) != 0;
    const uint64_t size = wrote ? ((static_cast<uint64_t>(a.nFileSizeHigh) << 32) | a.nFileSizeLow) : 0;
    Log("Probe: savenew " + m_saveCareer + "/" + Narrow(m_saveFile) + ": " +
        (wrote ? "written (" + std::to_string(size) + " bytes)" : std::string("NOT written 10 s later")) +
        (changed.empty() ? "; no other file of the career changed" : "; WARNING, other files:" + changed));
    m_saveBefore.clear();
}


// ---- v0.16.2: Stage 1 run 2 probes ------------------------------------------------------------------------------
bool Stage1Probe::IsSquadOrPlayer(APawn* p) {
    EngineBridge& eb = EngineBridge::Get();
    if (p == eb.PlayerPawn()) return true;
    UObject* wi = eb.WorldInfo();
    UObject* squad = (wi && eb.IsA(wi, "BioWorldInfo")) ? Field<UObject*>(wi, BioWorldInfo_PlayerSquad) : nullptr;
    return squad && eb.IsA(p, "BioPawn") && Field<UObject*>(p, BioPawn_Squad) == squad;
}

static UObject* PowerByName(UObject* pawn, const std::string& name, std::string* list) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pm = eb.IsA(pawn, "BioPawn") ? Field<UObject*>(pawn, BioPawn_PowerManager) : nullptr;
    if (!pm) return nullptr;
    auto& powers = Field<TArray<UObject*>>(pm, PowerManager_Powers);
    UObject* found = nullptr;
    for (int i = 0; powers.Data && i < powers.Count && i < 32; ++i) {
        UObject* pw = powers.Data[i];
        if (!pw) continue;
        const std::string n = eb.FNameToString(Field<FNameRaw>(pw, Power_PowerName));
        if (list) {
            char b[96];
            snprintf(b, sizeof(b), " rank %.1f cooldown %.1f", Field<float>(pw, Power_Rank), Field<float>(pw, Power_TimeUntilNextUse));
            *list += (list->empty() ? "" : ", ") + n + " (" + eb.Name(eb.ClassOf(pw)) + b + ")";
        }
        // "any": the first learned, non-passive power (the automated run doesn't know the squad's powers)
        const bool any = Lower(name) == "any" && Field<float>(pw, Power_Rank) >= 1.0f && Lower(n).find("passive") == std::string::npos;
        if (!found && !name.empty() && (any || Lower(n) == Lower(name))) found = pw;
    }
    return found;
}

void Stage1Probe::Powers(const std::string& tag) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* p = FindPawn(tag);
    if (!p) { Log("Probe: powers " + tag + ": no such pawn"); return; }
    std::string list;
    PowerByName(p, "", &list);
    Log("Probe: powers " + eb.NameWithNumber(p) + ": " + (list.empty() ? std::string("none (no PowerManager?)") : list));
}

// rankhelper <tag|hench> [apply [index|-1] [evo 1|2]] (v0.19.0): ME2's headless rank API, SFXPowerLevelUpHelper, on a
// squadmate: points, each power's rank and the cost of the next one; with "apply" power `index` (default: the first
// affordable) goes up a rank (IncreaseRank, for rank 4 EvolvePower(power, its EvolvedPowerClass<evo>), then ApplyChanges)
// and the pawn's own power is read before and after. In memory only (nothing is saved). Uses a live helper
// (a level's SFXSeqAct_CanSpendTallentPoints or the open squad screen's), never the class default object: the game
// copies that into every helper it creates.
void Stage1Probe::RankHelper(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    std::istringstream in(args);
    std::string tag, mode;
    int wantIndex = -1, evo = 0;
    in >> tag >> mode >> wantIndex >> evo;
    APawn* p = FindPawn(tag.empty() ? "hench" : tag);
    if (!p) { Log("Probe: rankhelper <tag|hench> [apply [index|-1] [evo 1|2]]: no such pawn"); return; }
    UClass* cls = eb.FindClass("SFXPowerLevelUpHelper");
    TArray<UObject*>* objs = eb.GObjects();
    if (!cls || !objs || !objs->Data) { Log("Probe: rankhelper: no SFXPowerLevelUpHelper class loaded"); return; }
    UObject* helper = nullptr;
    int n = 0;
    std::string list;
    for (int i = 0; i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !eb.IsA(o, cls)) continue;
        const std::string path = eb.FullPath(o, 4);
        const bool isDefault = path.find("Default__") != std::string::npos;
        if (++n <= 6) list += " " + path + (isDefault ? " (default)" : "");
        if (!helper && !isDefault && !eb.IsPendingKill(o)) helper = o;
    }
    Log("Probe: rankhelper: " + std::to_string(n) + " helper(s):" + list);
    if (!helper) { Log("Probe: rankhelper: no live helper (class defaults only); open the squad screen first"); return; }
    const char* kCls = "SFXPowerLevelUpHelper";
    Parms::LevelUpInit init{ eb.WorldInfo(), 0 };
    eb.Call(helper, "Initialize", kCls, &init);
    Parms::LevelUpSetPawn sp{ p, 0 };
    eb.Call(helper, "SetPawn", kCls, &sp);
    Parms::LevelUpPoints pts{ -1 };
    eb.Call(helper, "GetRemainingPoints", kCls, &pts);
    auto& powers = Field<TArray<UObject*>>(helper, LevelUpHelper_Powers);
    std::string line = "Probe: rankhelper " + eb.FullPath(helper, 3) + " on " + eb.NameWithNumber(p) + ": Initialize " +
                       std::to_string(init.ReturnValue) + ", SetPawn " + std::to_string(sp.ReturnValue) + ", points " +
                       std::to_string(pts.ReturnValue) + ", " + std::to_string(powers.Count) + " powers:";
    int first = -1;
    for (int i = 0; powers.Data && i < powers.Count && i < 12; ++i) {
        UObject* pw = powers.Data[i];
        Parms::LevelUpIndexFloat cur{ i, 0.0f };
        eb.Call(helper, "GetCurrentRank", kCls, &cur);
        Parms::LevelUpIndexInt avail{ i, 0 };
        eb.Call(helper, "GetAvailableRank", kCls, &avail);
        Parms::LevelUpIndexBool unl{ i, 0 };
        eb.Call(helper, "IsUnlocked", kCls, &unl);
        Parms::LevelUpCanIncrease can{ i, 0, 0 };
        eb.Call(helper, "CanIncreaseRank", kCls, &can);
        const std::string cost = can.ReturnValue ? " +1 costs " + std::to_string(can.nCostToIncrease) : std::string();
        char buf[200];
        snprintf(buf, sizeof(buf), " [%d %s rank %.1f avail %d%s%s]", i, pw ? eb.FNameToString(Field<FNameRaw>(pw, Power_PowerName)).c_str() : "?",
                 cur.ReturnValue, avail.ReturnValue, unl.ReturnValue ? "" : " locked", cost.c_str());
        line += buf;
        if (can.ReturnValue && (wantIndex < 0 ? first < 0 : i == wantIndex)) first = i;
    }
    Log(line);
    if (Lower(mode) != "apply" || first < 0) {
        eb.Call(helper, "CancelChanges", kCls, nullptr);
        Log(std::string("Probe: rankhelper: CancelChanges (") + (Lower(mode) != "apply" ? "no apply" : "no power can go up a rank") + ")");
        return;
    }
    UObject* pw = powers.Data[first];
    const std::string pname = eb.FNameToString(Field<FNameRaw>(pw, Power_PowerName));
    UObject* own = PowerByName(p, pname, nullptr);   // the pawn's own power (the helper's list may hold the same objects)
    const float before = own ? Field<float>(own, Power_Rank) : -1.0f;
    Parms::LevelUpIndexBool inc{ first, 0 };
    eb.Call(helper, "IncreaseRank", kCls, &inc);
    const float pending = own ? Field<float>(own, Power_Rank) : -1.0f;
    if (before >= 3.0f) {   // the step to rank 4 is ME2's evolution: the squad screen asks which of the two
        Parms::LevelUpIndexBool ce{ first, 0 };
        eb.Call(helper, "CanEvolvePower", kCls, &ce);
        UObject* c1 = Field<UObject*>(pw, Power_EvolvedPowerClass1);
        UObject* c2 = Field<UObject*>(pw, Power_EvolvedPowerClass2);
        UObject* chosen = evo == 1 ? c1 : evo == 2 ? c2 : nullptr;
        if (chosen) {
            Parms::LevelUpEvolve ev{ pw, chosen };
            eb.Call(helper, "EvolvePower", kCls, &ev);
        }
        Log("Probe: rankhelper: rank 4 is an evolution: CanEvolvePower " + std::to_string(ce.ReturnValue) + ", choices " +
            (c1 ? eb.Name(c1) : std::string("None")) + " / " + (c2 ? eb.Name(c2) : std::string("None")) + "; " +
            (chosen ? std::string("EvolvePower(") + eb.Name(chosen) + ")" : std::string("no evo given (rank 4 without one)")));
    }
    eb.Call(helper, "ApplyChanges", kCls, nullptr);
    Parms::LevelUpPoints after{ -1 };
    eb.Call(helper, "GetRemainingPoints", kCls, &after);
    char buf[360];
    snprintf(buf, sizeof(buf), "Probe: rankhelper apply %s: IncreaseRank -> %u; the pawn's power %s rank %.1f -> %.1f after IncreaseRank -> %.1f after ApplyChanges; points %d -> %d (the helper's power object %s the pawn's)",
             pname.c_str(), inc.ReturnValue, own ? eb.NameWithNumber(own).c_str() : "(none)", before, pending,
             own ? Field<float>(own, Power_Rank) : -1.0f, pts.ReturnValue, after.ReturnValue, own == pw ? "is" : "is not");
    Log(buf);
    std::string now;
    PowerByName(p, "", &now);
    Log("Probe: rankhelper: " + eb.NameWithNumber(p) + "'s powers now: " + now);
}

// talentpoints <tag> [n] (v0.19.0): a pawn's unspent points (BioPawn.TalentPoints); with n, BioPawn.AddTalentPoints(n)
// first (in memory only), so `rankhelper ... apply` has points to spend on a save that has none.
void Stage1Probe::TalentPoints(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    std::istringstream in(args);
    std::string tag;
    int n = 0;
    in >> tag >> n;
    APawn* p = FindPawn(tag.empty() ? "hench" : tag);
    if (!p || !eb.IsA(p, "BioPawn")) { Log("Probe: talentpoints <tag|hench> [n]: no such BioPawn"); return; }
    const int before = Field<int32_t>(p, BioPawn_TalentPoints);
    if (n > 0) {
        Parms::AddTalentPoints a{ n };
        eb.Call(p, "AddTalentPoints", "BioPawn", &a);
    }
    Log("Probe: talentpoints " + eb.NameWithNumber(p) + ": " + std::to_string(before) + (n > 0 ? " -> AddTalentPoints(" + std::to_string(n) + ") -> " +
        std::to_string(Field<int32_t>(p, BioPawn_TalentPoints)) : std::string()));
}

// v0.21.15 (me2-qa, B315-2: do a real level-up's points reach a client's copy?): grantxp <n>: BioPlayerController.GrantXP(n) on our
// PC (E:\ME LE 2 Dump\SFXGame.txt #14088: TotalXP += n, then BioLevelUpSystem.AttemptLevelUp for the squad), the path mission
// rewards take (BioSeqAct_GiveMissionXP). Logs Shepard's TotalXP and CharacterLevel and each henchman's level and unspent points,
// before and after.
void Stage1Probe::GrantXP(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    const float n = static_cast<float>(std::atof(args.c_str()));
    UObject* pc = eb.PC();
    if (n <= 0.0f || !pc || !eb.IsA(pc, "BioPlayerController")) { Log("Probe: grantxp <n>: n > 0, with a BioPlayerController"); return; }
    auto state = [&eb]() {
        std::string s;
        UClass* hench = eb.FindClass("SFXPawn_Henchman");
        for (APawn* p : eb.CollectPawns()) {
            if (!p || eb.IsPendingKill(p)) continue;
            if (eb.IsA(p, "SFXPawn_Player"))
                s += " " + eb.NameWithNumber(p) + " XP " + std::to_string(static_cast<int>(Field<float>(p, PawnPlayer_TotalXP))) +
                     " level " + std::to_string(Field<int32_t>(p, BioPawn_CharacterLevel)) + " points " + std::to_string(Field<int32_t>(p, BioPawn_TalentPoints)) + ";";
            else if (hench && eb.IsA(p, hench))
                s += " " + eb.NameWithNumber(p) + " level " + std::to_string(Field<int32_t>(p, BioPawn_CharacterLevel)) +
                     " points " + std::to_string(Field<int32_t>(p, BioPawn_TalentPoints)) + ";";
        }
        return s.empty() ? std::string(" (no player or henchman pawn)") : s;
    };
    const std::string before = state();
    Parms::GrantXP g{ n, 0 };
    const bool ok = eb.Call(pc, "GrantXP", "BioPlayerController", &g);
    Log("Probe: grantxp " + std::to_string(static_cast<int>(n)) + (ok ? "" : " (GrantXP not called)") + ": before" + before);
    Log("Probe: grantxp after" + state());
}

// cast <tag> <power> [target tag | nearest]: BioPlayerController.SquadOrderUsePower(name, pawn, 0, false, target).
void Stage1Probe::Cast(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    std::istringstream in(args);
    std::string tag, power, target;
    in >> tag >> power >> target;
    APawn* p = FindPawn(tag);
    if (!p || power.empty()) { Log("Probe: cast <tag|hench|player> <PowerName> [target tag|nearest]"); return; }
    UObject* pw = PowerByName(p, power, nullptr);
    if (!pw) { Log("Probe: cast: " + eb.NameWithNumber(p) + " has no power '" + power + "' (see powers)"); return; }
    APawn* t = nullptr;
    if (Lower(target) == "nearest" || target.empty()) {
        float best = 1e12f;
        for (APawn* e : eb.CollectPawns()) {
            if (IsSquadOrPlayer(e) || !eb.IsA(e, "BioPawn")) continue;
            Parms::FloatReturn h{ -1 };
            eb.Call(e, "GetCurrentHealth", "BioPawn", &h);
            if (h.ReturnValue <= 0) continue;
            Parms::IsHostile hostile{ e, 0 };          // v0.16.8: hostiles only
            eb.Call(p, "IsHostile", "Pawn", &hostile);
            if (!hostile.ReturnValue) continue;
            const float d = (eb.Location(e) - eb.Location(p)).SizeSquared();
            if (d < best) { best = d; t = e; }
        }
    } else {
        t = FindPawn(target);
    }
    UObject* pc = eb.PC();
    Parms::SquadOrderUsePower o{};
    o.nmPower = Field<FNameRaw>(pw, Power_PowerName);
    o.pPawn = p;
    o.nQueue = 0;
    o.bShowIndicator = 0;
    o.pDesiredTarget = t;
    const float cdBefore = Field<float>(pw, Power_TimeUntilNextUse);
    const bool called = pc && eb.Call(pc, "SquadOrderUsePower", "BioPlayerController", &o);
    // v0.19.43 (me2-qa 000585): the player's own path (SFXGameModeDefault.TryUsePower, the hotkeys; the UsePower cheat too)
    // applies the order at once with ApplyTacticalOrders; without it the host's Shepard's order never ran
    Parms::NoParms n{};
    const bool applied = called && eb.Call(pc, "ApplyTacticalOrders", "BioPlayerController", &n);
    Log("Probe: cast " + eb.NameWithNumber(p) + " " + eb.FNameToString(o.nmPower) + " at " + (t ? eb.NameWithNumber(t) : std::string("(no target)")) +
        ": SquadOrderUsePower called " + std::to_string(called) + ", ApplyTacticalOrders " + std::to_string(applied) +
        ", cooldown before " + std::to_string(cdBefore));
    m_castCheckAtMs = EngineBridge::NowMs() + 1500.0;
    // v0.19.44 (000590): ApplyTacticalOrders (dump SFXGame.txt #13601) only switches a player pawn in the explore action state
    // to combat and returns, keeping the order; the next call runs it (the hotkeys get that call from the game). Apply it
    // again 0.5 s and 1.0 s later (a no-op once the order has run).
    m_castReapplyAtMs = called ? EngineBridge::NowMs() + 500.0 : 0;
    m_castReapplies = 0;
    m_castPawn = p;
    m_castPower = eb.FNameToString(o.nmPower);
}

void Stage1Probe::Doors() {
    EngineBridge& eb = EngineBridge::Get();
    UClass* door = eb.FindClass("SFXDoor");
    TArray<UObject*>* objs = eb.GObjects();
    APawn* me = eb.PlayerPawn();
    if (!door || !objs || !me) { Log("Probe: doors: no SFXDoor class / objects / player"); return; }
    struct D { float dist; UObject* d; };
    std::vector<D> ds;
    for (int32_t i = 0; i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !eb.IsA(o, door) || eb.IsPendingKill(o) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        if (Field<UObject*>(o, Actor_WorldInfo) != eb.WorldInfo()) continue;
        ds.push_back({ (eb.Location(o) - eb.Location(me)).Size(), o });
    }
    std::sort(ds.begin(), ds.end(), [](const D& a, const D& b) { return a.dist < b.dist; });
    static const char* kState[] = { "Closed", "Open", "Hackable", "PlotLocked", "Disabled" };
    for (size_t i = 0; i < ds.size() && i < 12; ++i) {
        const uint8_t st = Field<uint8_t>(ds[i].d, Door_CurrentDoorState);
        char b[64];
        snprintf(b, sizeof(b), " %.0f units", ds[i].dist);
        Log("Probe: doors:   " + eb.FullPath(ds[i].d) + " (" + eb.Name(eb.ClassOf(ds[i].d)) + ") state " + std::to_string(st) + " " +
            (st < 5 ? kState[st] : "?") + b);
    }
    Log("Probe: doors: " + std::to_string(ds.size()) + " SFXDoor actors in this world");
}

void Stage1Probe::Plot(int id) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    UObject* table = (wi && eb.IsA(wi, "BioWorldInfo")) ? Field<UObject*>(wi, BioWorldInfo_GlobalVariables) : nullptr;
    if (!table) { Log("Probe: plot: no global variable table (m_oGlobalVariables None)"); return; }
    Parms::PlotGetBool g{ id, 0 };
    const bool called = eb.Call(table, "GetBool", "BioGlobalVariableTable", &g);
    auto& bits = Field<TArray<int32_t>>(table, GlobalVars_BoolVariables);
    int raw = -1;
    if (bits.Data && id >= 0 && id / 32 < bits.Count) raw = (bits.Data[id / 32] >> (id % 32)) & 1;
    Log("Probe: plot bool " + std::to_string(id) + ": GetBool " + (called ? std::to_string(g.ReturnValue) : std::string("not called")) +
        ", raw bit " + std::to_string(raw) + " (BoolVariables " + std::to_string(bits.Count) + " words, table " + eb.FullPath(table) + ")");
}

void Stage1Probe::Enemies() {
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = eb.PlayerPawn();
    int n = 0;
    for (APawn* p : eb.CollectPawns()) {
        if (IsSquadOrPlayer(p)) continue;
        Parms::FloatReturn h{ -1 };
        if (eb.IsA(p, "BioPawn")) eb.Call(p, "GetCurrentHealth", "BioPawn", &h);
        AController* c = eb.ControllerOf(p);
        char b[96];
        snprintf(b, sizeof(b), " health %.0f, %.0f units", h.ReturnValue, me ? (eb.Location(p) - eb.Location(me)).Size() : -1.0f);
        Log("Probe: enemies:   " + eb.FullPath(p) + " class " + eb.Name(eb.ClassOf(p)) + " tag " + eb.FNameToString(eb.TagOf(p)) +
            " ctrl " + (c ? eb.Name(eb.ClassOf(c)) : "None") + b);
        ++n;
    }
    UClass* fac = eb.FindClass("SFXSeqAct_AIFactory");
    TArray<UObject*>* objs = eb.GObjects();
    int nf = 0;
    for (int32_t i = 0; fac && objs && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !eb.IsA(o, fac) || eb.IsPendingKill(o) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        if (++nf > 12) continue;
        Log("Probe: enemies: factory " + eb.FullPath(o, 10) + ": " + std::to_string(Field<TArray<UObject*>>(o, ActorFactory_SpawnPoints).Count) +
            " spawn points, SpawnCount " + std::to_string(Field<int32_t>(o, ActorFactory_SpawnCount)) + ", spawned " +
            std::to_string(Field<int32_t>(o, ActorFactory_SpawnedCount)));
    }
    Log("Probe: enemies: " + std::to_string(n) + " pawns outside the squad, " + std::to_string(nf) + " SFXSeqAct_AIFactory objects loaded");
}

// The live key bindings of the Default game mode (SFXGameModeManager.GameModes[0].Bindings), stride checked.
void Stage1Probe::Keybinds(const std::string& filter) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    UObject* mgr = (pc && eb.IsA(pc, "BioPlayerController")) ? Field<UObject*>(pc, BioPC_GameModeManager2) : nullptr;
    if (!mgr) { Log("Probe: keybinds: no game mode manager"); return; }
    auto& modes = Field<TArray<UObject*>>(mgr, GameModeManager_GameModes);
    const std::string f = Lower(filter);
    for (int m = 0; modes.Data && m < modes.Count && m < 16; ++m) {
        UObject* mode = modes.Data[m];
        if (!mode) continue;
        auto& binds = Field<TArray<uint8_t>>(mode, GameModeBase_Bindings);
        if (!binds.Data || binds.Count <= 0 || binds.Count > 2000) continue;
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
        if (!stride) { Log("Probe: keybinds: mode " + std::to_string(m) + " (" + eb.Name(eb.ClassOf(mode)) + "): bindings unreadable"); continue; }
        int shown = 0;
        for (int i = 0; i < binds.Count; ++i) {
            const uint8_t* e = binds.Data + i * stride;
            const std::string name = eb.FNameToString(*reinterpret_cast<const FNameRaw*>(e + KeyBind_Name));
            const std::string cmd = EngineBridge::FStringToUtf8(*reinterpret_cast<const FStringRaw*>(e));
            if (!f.empty() && Lower(name).find(f) == std::string::npos && Lower(cmd).find(f) == std::string::npos) continue;
            if (++shown > 40) continue;
            Log("Probe: keybinds: mode " + std::to_string(m) + " " + name + " -> " + cmd);
        }
        Log("Probe: keybinds: mode " + std::to_string(m) + " (" + eb.Name(eb.ClassOf(mode)) + "): " + std::to_string(binds.Count) +
            " bindings, stride " + Hex(stride) + ", " + std::to_string(shown) + " matching");
    }
}


// ---- v0.16.8: Stage 1 run 4 probes (WORKLIST_2026-10-17 §2 one-PC combat, §3 RESEARCH_LE2 rows) ------------------------
static bool MoveTo(APawn* p, const FVector& at) {
    Parms::SetLocation s{};
    s.NewLocation = { at.X, at.Y, at.Z };
    return EngineBridge::Get().Call(p, "SetLocation", "Actor", &s) && s.ReturnValue != 0;
}

// v0.21.62 (me2-qa 002147: a client's 'goto nearest' picked an enemy of 103's design level, kept shown by the recipe, while 103's
// art level wasn't loaded there: Garrus was put beside it and fell 25739, then 196285 units): world geometry within 3000 units under
// a spot (Actor.Trace from the PlayerController, actors not traced)
static bool FloorUnder(const FVector& at) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    if (!pc) return true;   // can't tell: as before
    Parms::ActorTrace t{};
    t.TraceStart = { at.X, at.Y, at.Z };
    t.TraceEnd = { at.X, at.Y, at.Z - 3000.0f };
    t.bTraceActors = 0;
    if (!eb.Call(pc, "Trace", "Actor", &t)) return true;
    return t.ReturnValue != nullptr;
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

// A pawn by tag/name, else any live object of this world whose name or path (or the end of its path) matches: an actor,
// or an actor factory (SFXSeqAct_AIFactory and friends: its first spawn point).
AActor* Stage1Probe::FindActor(const std::string& what, std::string* how) {
    EngineBridge& eb = EngineBridge::Get();
    m_hiddenHint.clear();
    if (APawn* p = FindPawn(what)) { if (how) *how = "pawn " + eb.NameWithNumber(p); return p; }
    const std::string want = Lower(what);
    TArray<UObject*>* objs = eb.GObjects();
    UClass* actor = eb.FindClass("Actor");
    UClass* fac = eb.FindClass("SeqAct_ActorFactory");
    for (int32_t i = 0; objs && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        const bool isActor = eb.IsA(o, actor), isFac = !isActor && eb.IsA(o, fac);
        if (!isActor && !isFac) continue;
        if (Lower(eb.NameWithNumber(o)) != want) {
            const std::string path = Lower(eb.FullPath(o, 12));
            const bool tail = path.size() > want.size() && path.compare(path.size() - want.size(), want.size(), want) == 0 &&
                              path[path.size() - want.size() - 1] == '.';
            if (path != want && !tail) continue;
        }
        if (eb.IsPendingKill(o)) {   // v0.21.30: a match that is going away (its level streamed out): say so
            if (isActor && m_hiddenHint.empty()) { const std::string full = eb.FullPath(o, 12); m_hiddenHint = full.substr(0, full.find('.')); }
            continue;
        }
        if (isActor) {
            if (Field<UObject*>(o, Actor_WorldInfo) != eb.WorldInfo()) {   // v0.21.28: say which level, if it's one that isn't shown
                if (m_hiddenHint.empty()) { const std::string full = eb.FullPath(o, 12); m_hiddenHint = full.substr(0, full.find('.')); }
                continue;
            }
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

// v0.21.28 (me2-qa 001878-001880): the last FindActor's match in a level that isn't shown, for the caller's "nothing called" line
std::string Stage1Probe::HiddenHint() const {
    return m_hiddenHint.empty() ? std::string() : " (it is in " + m_hiddenHint + ", which isn't visible here or is streaming out: `streaming show " + m_hiddenHint + " keep` first)";
}

// goto nearest: the nearest living hostile (Pawn.IsHostile from Shepard), else the nearest actor-factory spawn point
// (wildlife and waves that haven't spawned yet), so a command file needs no names.
AActor* Stage1Probe::NearestHostileOrSpawn(std::string* how) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = eb.PlayerPawn();
    if (!me) return nullptr;
    AActor* best = nullptr;
    float bd = 1e18f;
    for (APawn* p : eb.CollectPawns()) {
        if (p == me || IsSquadOrPlayer(p) || PawnIsDead(p)) continue;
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

// face <tag|name|path|nearest> [seconds] [up]: turn our view (the PlayerController's rotation, yaw and pitch) and our pawn (yaw) at
// the target, and keep them there for that long (default 5 s, at most 60, 0 = once), so a held fire click lands on it. ME1's
// probe (v0.20.25), ported in v0.19.50 (me2-qa's 000627: after `goto` a client's possessed Miranda faced a wall).
bool Stage1Probe::FaceOnce(bool log) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = eb.PlayerPawn();
    UObject* pc = eb.PC();
    AActor* t = m_faceTarget;
    if (!me || !pc || !t || !eb.IsLiveObject(t) || eb.IsPendingKill(t)) return false;
    // v0.19.51 (000633): the crosshair's trace starts at the camera (over the shoulder, above the pawn), so aim from there, at
    // the target's chest (its location is its middle; m_faceUp above it, default 30); the camera moves with the view, so the
    // held aim settles over a few ticks.
    FVector eye = eb.Location(me) + FVector(0, 0, 60.0f);
    bool fromCamera = false;
    Parms::GetPlayerViewPoint vp{};
    if (eb.Call(pc, "GetPlayerViewPoint", "Controller", &vp) && (vp.out_Location.X != 0 || vp.out_Location.Y != 0 || vp.out_Location.Z != 0)) {
        eye = FVector(vp.out_Location.X, vp.out_Location.Y, vp.out_Location.Z);
        fromCamera = true;
    }
    const FVector at = eb.Location(t) + FVector(0, 0, m_faceUp);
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
        // v0.19.77 (000738): the camera swings round the pawn as the view turns, so its distance changed with no move; the pawn's too
        char b[280];
        snprintf(b, sizeof(b), ": %.0f units away from our %s (our pawn %.0f), its chest (+%.0f) %.0f %s it; view yaw %d, pitch %d (%.1f degrees)", d.Size(),
                 fromCamera ? "camera" : "eye", (eb.Location(t) - eb.Location(me)).Size(), m_faceUp, std::fabs(d.Z), d.Z < 0 ? "below" : "above", yaw, pitch,
                 pitch * 180.0 / 32768.0);
        Log("Probe: face " + eb.NameWithNumber(t) + " (" + std::string(eb.Name(eb.ClassOf(me))) + " " + eb.NameWithNumber(me) + ")" + b);
    }
    return true;
}

void Stage1Probe::Face(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    std::istringstream in(args);
    std::string what;
    double s = 5.0;
    float up = 30.0f;
    in >> what >> s >> up;
    m_faceUp = up;
    std::string how;
    AActor* t = nullptr;
    // v0.19.52 (000635): `goto nearest ;; after 1000 face nearest` picked BioPawn_3 for the goto and BioPawn_4 (3560 units) for the
    // face. `face nearest` within 60 s of a goto now takes the goto's target while it lives, and says how far our pawn is from where
    // the goto put it.
    if (Lower(what) == "nearest" && m_gotoTarget && EngineBridge::NowMs() - m_gotoAtMs < 60000.0 && eb.WorldEpoch() == m_gotoEpochF &&
        eb.IsLiveObject(m_gotoTarget) && !eb.IsPendingKill(m_gotoTarget) && !(eb.IsA(m_gotoTarget, "Pawn") && PawnIsDead(static_cast<APawn*>(m_gotoTarget)))) {
        t = m_gotoTarget;
        how = "the last goto's target " + eb.NameWithNumber(t);
    }
    if (!t && !what.empty()) t = Lower(what) == "nearest" ? NearestHostileOrSpawn(&how) : FindActor(what, &how);
    if (m_gotoPawn && eb.PlayerPawn() && EngineBridge::NowMs() - m_gotoAtMs < 60000.0 && eb.WorldEpoch() == m_gotoEpochF) {
        char g[200];
        snprintf(g, sizeof(g), "Probe: face: %s %s; our pawn is %.0f units from where the goto put %s %.1f s ago",
                 eb.PlayerPawn() == m_gotoPawn ? "same pawn as the goto," : "ANOTHER pawn than the goto's,",
                 eb.NameWithNumber(eb.PlayerPawn()).c_str(), (eb.Location(eb.PlayerPawn()) - m_gotoSpot).Size(),
                 eb.NameWithNumber(m_gotoPawn).c_str(), (EngineBridge::NowMs() - m_gotoAtMs) / 1000.0);
        Log(g);
    }
    m_faceTarget = t;
    m_faceUntilMs = 0;
    if (!t || !FaceOnce(true)) {
        Log("Probe: face <tag|name|path|nearest> [seconds] [height above its middle, 30]: " + (!eb.PlayerPawn() || !eb.PC() ? std::string("no player pawn or controller")
                                                                 : "nothing called '" + what + "' here" + HiddenHint()));
        m_faceTarget = nullptr;
        return;
    }
    if (s > 0) {
        m_faceUntilMs = EngineBridge::NowMs() + std::min(s, 60.0) * 1000.0;
        m_faceEpoch = eb.WorldEpoch();
        Log("Probe: face: held on " + how + " for " + std::to_string(static_cast<int>(std::min(s, 60.0))) + " s");
    }
}

// v0.21.28 (automation item 3, docs/COORDINATOR/AUTOMATION_PLAN.md): shoot <tag|name|path|nearest> [ms 1500] [height 30]: hold the
// view on the target (face) and fire our weapon with PlayerController.StartFire(0) (ME2 dump Engine.txt #3999: Pawn.StartFire
// unless in cinematic mode), StopFire(0) after <ms> (100-10000). The shots are the game's own: damage, Kismet TakeDamage events.
void Stage1Probe::Shoot(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    std::istringstream in(args);
    std::string what;
    double ms = 1500.0;
    float up = 30.0f;
    in >> what >> ms >> up;
    ms = std::max(100.0, std::min(ms, 10000.0));
    UObject* pc = eb.PC();
    if (what.empty() || !pc || !eb.PlayerPawn()) { Log("Probe: shoot <tag|name|path|nearest> [ms 100-10000] [height]: " + std::string(what.empty() ? "no target" : "no player pawn or controller")); return; }
    char fa[160];
    snprintf(fa, sizeof(fa), "%s %.1f %.0f", what.c_str(), ms / 1000.0 + 0.5, up);
    Face(fa);
    if (!m_faceTarget) { Log("Probe: shoot: nothing to aim at ('" + what + "'), not fired"); return; }
    Parms::PCFireMode f{ 0 };
    // v0.21.62 (me2-qa 002138: two client shoots at 103's hub, no 'own fire', and the host replayed no shot of the client's Garrus in
    // the whole run): the weapon in hand, its state and ammo at StartFire, and at StopFire how many rounds it used
    APawn* me = eb.PlayerPawn();
    m_shootWeapon = Field<UObject*>(me, Pawn_Weapon);
    if (m_shootWeapon && !eb.IsLiveObject(m_shootWeapon)) m_shootWeapon = nullptr;
    m_shootUsed0 = m_shootWeapon && eb.IsA(m_shootWeapon, "SFXWeapon") ? Field<float>(m_shootWeapon, SFXWeapon_AmmoUsedCount) : 0.0f;
    m_shootUsedLast = m_shootUsed0; m_shootUsedSum = 0; m_shootReloads = 0;   // v0.21.68
    const std::string before = ShootWeaponState(m_shootWeapon);
    // v0.21.66 (me2-qa 002185/002197: 1 round per 2-2.5 s shoot): BioPawn.Tick (SFXGame.txt #8187) calls StopFire on a human-controlled pawn
    // whose Controller.bFire is 0, as the fire key's release does; the probe holds bFire at 1 until its StopFire (Tick)
    Field<uint8_t>(pc, Controller_bFire) = 1;
    const bool ok = eb.Call(pc, "StartFire", "PlayerController", &f);
    if (!ok) Field<uint8_t>(pc, Controller_bFire) = 0;
    m_shootStopMs = ok ? EngineBridge::NowMs() + ms : 0;
    m_shootEpoch = eb.WorldEpoch();
    // v0.21.63 (me2-qa 002156: on the client's possessed Garrus, StartFire left the rifle Active with 0 rounds used): the gates on the
    // way (PlayerController.StartFire -> Pawn.StartFire, which returns on bNoWeaponFiring -> SFXInventoryManager.StartFire ->
    // SFXWeapon.StartBurstFire -> Weapon.StartFire -> BeginFire; ME2 dump Engine.txt #3999/#17700, SFXGame.txt #26704) are logged, and
    // a weapon still Active after the call is started directly (Weapon.StartFire)
    UObject* w = Field<UObject*>(me, Pawn_Weapon);
    Parms::NameReturn pcs{};
    const std::string pcState = eb.Call(pc, "GetStateName", "Object", &pcs) ? eb.FNameToString(pcs.ReturnValue) : std::string("?");
    const bool noFire = (Field<uint32_t>(me, Pawn_Flags5E0) & Pawn_bNoWeaponFiring) != 0;
    std::string direct;
    if (ok && w && eb.IsLiveObject(w)) {
        Parms::NameReturn ws{};
        if (eb.Call(w, "GetStateName", "Object", &ws) && eb.FNameToString(ws.ReturnValue) == "Active") {
            Parms::PCFireMode wf{ 0 };
            const bool dok = eb.Call(w, "StartFire", "Weapon", &wf);
            m_shootDirect = dok ? w : nullptr;
            direct = std::string("; still Active, so Weapon.StartFire called directly: ") + (dok ? "ok, now " + ShootWeaponState(w) : std::string("FAILED"));
        }
    }
    Log("Probe: shoot " + eb.NameWithNumber(m_faceTarget) + ": StartFire " + (ok ? "called, StopFire in " + std::to_string(static_cast<int>(ms)) + " ms" : "FAILED") +
        "; " + eb.NameWithNumber(me) + " holds " + before + ", after StartFire " + ShootWeaponState(w) + "; controller state " + pcState +
        ", bNoWeaponFiring " + (noFire ? "SET" : "0") + direct);
}

// v0.21.62 (me2-qa 002147: the recipe's X weapon swap on the client's possessed Garrus logged nothing): weapon [part of a class name]:
// lists our pawn's inventory, or puts the first weapon whose class contains the text in its hand (BioPawn.SetWeaponImmediately)
void Stage1Probe::Weapon(const std::string& arg) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = eb.PlayerPawn();
    if (!me) { Log("Probe: weapon: no player pawn"); return; }
    UObject* inv = Field<UObject*>(me, Pawn_InvManager);
    UObject* it = inv && eb.IsLiveObject(inv) && !eb.IsPendingKill(inv) ? Field<UObject*>(inv, InvManager_InventoryChain) : nullptr;
    std::string list;
    UClass* pick = nullptr;
    const std::string want = Lower(arg);
    for (int i = 0; it && eb.IsLiveObject(it) && i < 32; ++i, it = Field<UObject*>(it, Inventory_Next)) {
        if (eb.IsPendingKill(it) || !eb.IsA(it, "SFXWeapon")) continue;
        const std::string cn = eb.Name(eb.ClassOf(it));
        list += (list.empty() ? "" : ", ") + cn;
        if (!pick && !want.empty() && Lower(cn).find(want) != std::string::npos) pick = eb.ClassOf(it);
    }
    if (want.empty() || !pick) {
        Log("Probe: weapon: " + eb.NameWithNumber(me) + " holds " + ShootWeaponState(Field<UObject*>(me, Pawn_Weapon)) + "; inventory: " +
            (list.empty() ? std::string("no weapons") : list) + (want.empty() ? std::string() : "; nothing matches '" + arg + "'"));
        return;
    }
    Parms::SetWeaponImmediately s{};
    s.cWeapon = pick;
    const bool ok = eb.Call(me, "SetWeaponImmediately", "BioPawn", &s) && s.ReturnValue;
    Log("Probe: weapon: " + eb.NameWithNumber(me) + " takes " + eb.Name(pick) + ": " + (ok ? "ok, holds " : "refused, holds ") + ShootWeaponState(Field<UObject*>(me, Pawn_Weapon)));
}

// v0.21.68 (me2-qa 002269): adds the rounds since the last sample; a drop in AmmoUsedCount is a reload (the count starts again at 0)
void Stage1Probe::SampleShootAmmo(UObject* w) {
    EngineBridge& eb = EngineBridge::Get();
    if (!w || w != m_shootWeapon || !eb.IsLiveObject(w) || !eb.IsA(w, "SFXWeapon")) return;
    const float now = Field<float>(w, SFXWeapon_AmmoUsedCount);
    if (now >= m_shootUsedLast) m_shootUsedSum += now - m_shootUsedLast;
    else { m_shootUsedSum += now; ++m_shootReloads; }
    m_shootUsedLast = now;
}

std::string Stage1Probe::ShootWeaponState(UObject* w) {
    EngineBridge& eb = EngineBridge::Get();
    if (!w || !eb.IsLiveObject(w)) return "no weapon";
    Parms::NameReturn r{};
    const std::string st = eb.Call(w, "GetStateName", "Object", &r) ? eb.FNameToString(r.ReturnValue) : std::string("?");
    std::string s = eb.NameWithNumber(w) + " (state " + st;
    if (eb.IsA(w, "SFXWeapon"))
        s += ", used " + std::to_string(static_cast<int>(Field<float>(w, SFXWeapon_AmmoUsedCount))) + " of a " + std::to_string(static_cast<int>(Field<float>(w, SFXWeapon_MagSizeValue))) + " magazine";
    return s + ")";
}

// goto <tag|name|path|factory path> [units]: Shepard next to it (default 600 units, on the side he is on, facing it), then
// the squad beside him. SetLocation refuses spots inside geometry, so a few distances and heights are tried.
void Stage1Probe::Goto(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    std::istringstream in(args);
    std::string what;
    float dist = 600.0f;
    in >> what >> dist;
    APawn* me = eb.PlayerPawn();
    // v0.21.185 (me2-qa 003500, PtyMtL: goto put Shepard on the floor above the statue): 'goto x,y,z' puts him on that spot (tried
    // at z, z+40 and z+150; SetLocation refuses spots inside geometry) and leaves his view as it was
    {
        float xyz[3];
        if (me && std::sscanf(what.c_str(), "%f,%f,%f", &xyz[0], &xyz[1], &xyz[2]) == 3) {
            CoverLE2::LeaveOwn("goto");   // v0.21.191: cover would pull him back
            const FVector from = eb.Location(me);
            bool ok = false;
            FVector dest(xyz[0], xyz[1], xyz[2]);
            for (float up : { 0.0f, 40.0f, 150.0f }) {
                dest = FVector(xyz[0], xyz[1], xyz[2] + up);
                if ((ok = MoveTo(me, dest))) break;
            }
            const FVector at = eb.Location(me);
            char b[200];
            snprintf(b, sizeof(b), "Probe: goto %.0f,%.0f,%.0f: %s, Shepard moved %.0f units, now at (%.0f, %.0f, %.0f)", xyz[0], xyz[1], xyz[2],
                     ok ? "OK" : "SetLocation REFUSED every height", (at - from).Size(), at.X, at.Y, at.Z);
            Log(b);
            return;
        }
    }
    std::string how;
    AActor* t = (me && !what.empty()) ? (Lower(what) == "nearest" ? NearestHostileOrSpawn(&how) : FindActor(what, &how)) : nullptr;
    if (!t) { Log("Probe: goto <tag|name|path|factory path> [units]: " + (me ? "nothing called '" + what + "' here" + HiddenHint() : std::string("no player pawn"))); return; }
    CoverLE2::LeaveOwn("goto");   // v0.21.191: cover would pull him back
    const FVector tl = eb.Location(t), from = eb.Location(me);
    FVector dir = from - tl;
    dir.Z = 0;
    const float len = dir.Size2D();
    dir = len > 1.0f ? dir * (1.0f / len) : FVector(1, 0, 0);
    FVector dest;
    bool ok = false;
    int floorless = 0;
    for (float scale : { 1.0f, 0.6f, 1.5f }) {
        for (float up : { 40.0f, 150.0f, 300.0f }) {
            dest = tl + dir * (dist * scale);
            dest.Z = tl.Z + up;
            if (!FloorUnder(dest)) { ++floorless; continue; }   // v0.21.62
            if ((ok = MoveTo(me, dest))) break;
        }
        if (ok) break;
    }
    if (!ok && floorless == 9) {
        Log("Probe: goto " + what + ": no floor under any spot near " + eb.NameWithNumber(t) + " here (its art level not loaded on this screen?): not moved");
        return;
    }
    if (UObject* pc = eb.PC()) {               // face the target (the PlayerController's rotation is the view)
        const double yaw = std::atan2(tl.Y - dest.Y, tl.X - dest.X) * 32768.0 / 3.14159265358979;
        Field<FRotator>(pc, Actor_Rotation).Yaw = static_cast<int32_t>(yaw);
    }
    const FVector side(-dir.Y, dir.X, 0);
    int moved = 0, n = 0, others = 0;
    // v0.21.59 (me2-qa 002112: after a client's goto, 'DIVERGE player1/tag1 location' 425-995 apart for 62 s: the client's goto had put
    // its copy of the host's Shepard beside it, and a host standing still sends no sample that moves it back): in a session a pawn
    // another screen moves stays put (on a client every squad pawn but ours is the host's; on the host, a pawn a client plays)
    NetManager& net = NetManager::Get();
    for (APawn* p : eb.CollectPawns()) {
        if (p == me || !IsSquadOrPlayer(p)) continue;
        if (net.IsClient() || (net.IsHost() && PortSquad::Get().IsPlayerPawn(p))) { ++others; continue; }
        const float off = (n % 2 ? -150.0f : 150.0f) * static_cast<float>(1 + n / 2);
        ++n;
        if (MoveTo(p, dest + side * off + dir * 100.0f)) ++moved;
    }
    char b[240];
    snprintf(b, sizeof(b), ": %s, Shepard moved %.0f units, now %.0f from it; %d of %d squadmates moved beside him%s",
             ok ? "OK" : "SetLocation REFUSED every spot", (eb.Location(me) - from).Size(), (eb.Location(me) - tl).Size(), moved, n,
             others ? (" (" + std::to_string(others) + " moved by another screen left alone)").c_str() : "");
    Log("Probe: goto " + how + b);
    if (ok) { m_gotoTarget = t; m_gotoPawn = me; m_gotoSpot = eb.Location(me); m_gotoAtMs = EngineBridge::NowMs(); m_gotoEpochF = eb.WorldEpoch(); }
}

// fight: the nearest living hostiles (Pawn.IsHostile from Shepard): distance, health, controller state, whether they are
// in combat (Controller.IsInCombat) and what they target (BioAiController.GetTarget).
// v0.21.188 (me2-qa 003572, PtyMtL vault: 13 rounds of 'shoot nearest' left 6 of the waves): `fight kill` on the host or alone deals
// every living hostile a lethal hit from our pawn through Pawn.TakeDamage (EngineBridge::ApplyDamage), the game's own death, so XP,
// Kismet death events and a CombatController's Fight Done run as they would; refused on a client (the host's game decides deaths)
void Stage1Probe::Fight(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = eb.PlayerPawn();
    if (!me) { Log("Probe: fight: no player pawn"); return; }
    if (Lower(args) == "kill") {
        if (NetManager::Get().IsClient()) { Log("Probe: fight kill: refused on a client (the host's game decides deaths)"); return; }
        int n = 0, left = 0;
        for (APawn* p : eb.CollectPawns()) {
            if (IsSquadOrPlayer(p) || PawnIsDead(p)) continue;
            Parms::IsHostile h{ p, 0 };
            eb.Call(me, "IsHostile", "Pawn", &h);
            if (!h.ReturnValue) continue;
            const bool ok = eb.ApplyDamage(p, 1.0e6f, me, "SFXDamageType_Default");
            ++n;
            if (!PawnIsDead(p)) ++left;
            Log("Probe: fight kill: " + eb.NameWithNumber(p) + " (" + eb.Name(eb.ClassOf(p)) + "): TakeDamage " + (ok ? "called" : "FAILED") +
                (PawnIsDead(p) ? ", dead" : ", still alive"));
        }
        Log("Probe: fight kill: " + std::to_string(n) + " hostiles hit, " + std::to_string(left) + " still alive; a new wave needs another 'fight kill'");
        return;
    }
    struct H { float d; APawn* p; };
    std::vector<H> hs;
    int others = 0;
    for (APawn* p : eb.CollectPawns()) {
        if (IsSquadOrPlayer(p) || PawnIsDead(p)) continue;
        Parms::IsHostile h{ p, 0 };
        eb.Call(me, "IsHostile", "Pawn", &h);
        if (!h.ReturnValue) { ++others; continue; }
        hs.push_back({ (eb.Location(p) - eb.Location(me)).Size(), p });
    }
    std::sort(hs.begin(), hs.end(), [](const H& a, const H& b) { return a.d < b.d; });
    for (size_t i = 0; i < hs.size() && i < 5; ++i) {
        APawn* p = hs[i].p;
        AController* c = eb.ControllerOf(p);
        Parms::FloatReturn hp{ -1 };
        eb.Call(p, "GetCurrentHealth", "BioPawn", &hp);
        Parms::IsInCombat ic{ 0, 0 };
        if (c) eb.Call(c, "IsInCombat", "Controller", &ic);
        Parms::ObjectReturn tg{};
        if (c && eb.IsA(c, "BioAiController")) eb.Call(c, "GetTarget", "BioAiController", &tg);
        char b[160];
        snprintf(b, sizeof(b), " %.0f units, health %.0f, in combat %u", hs[i].d, hp.ReturnValue, ic.ReturnValue);
        Log("Probe: fight:   " + eb.FullPath(p) + " (" + eb.Name(eb.ClassOf(p)) + ", tag " + eb.FNameToString(eb.TagOf(p)) + ")" + b +
            ", ctrl " + (c ? std::string(eb.Name(eb.ClassOf(c))) + " state " + StateOf(c) : std::string("None")) +
            ", target " + (tg.ReturnValue ? eb.NameWithNumber(static_cast<UObject*>(tg.ReturnValue)) : std::string("none")));
    }
    Parms::IsInCombat mine{ 0, 0 };
    if (AController* c = eb.ControllerOf(me)) eb.Call(c, "IsInCombat", "Controller", &mine);
    Log("Probe: fight: " + std::to_string(hs.size()) + " living hostiles, " + std::to_string(others) + " other pawns; Shepard in combat " +
        std::to_string(mine.ReturnValue) + (hs.empty() ? std::string() : "; 'goto " + eb.NameWithNumber(hs[0].p) + "' reaches the nearest"));
}

// reply <n> [queue|select]: BioConversation.QueueReply / SelectReply(n) on m_oCurrentConversation (RESEARCH_LE2 E3). n is the
// wheel position (0 = the first entry of m_lstCurrentReplyIndices), not a reply index from convinfo (v0.19.8 E3.5).
// The game's own pick (E2): SFXGameModeConversation.SelectResponse -> m_nSelectedReply = wheel slot, then m_nCurrentReply.
void Stage1Probe::Reply(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    std::istringstream in(args);
    int n = -1;
    std::string first, how = "queue";
    in >> first >> how;
    if (how.empty()) how = "queue";
    UObject* wi = eb.WorldInfo();
    UObject* conv = (wi && eb.IsA(wi, "BioWorldInfo")) ? Field<UObject*>(wi, BioWorldInfo_CurrentConversation) : nullptr;
    // v0.21.174 (me2-qa 003421/003428/003433: PtyMtL's car-ride wheels change size by run, and the leaving reply is the last position):
    // `reply last` takes the highest filled position (reply index >= 0); `reply auto` is the same but only on an open wheel, and on
    // an NPC line or with no conversation it logs one short line and does nothing
    const std::string word = Lower(first);
    if (word == "last" || word == "auto") {
        const TArray<int32_t>* li = conv ? &Field<TArray<int32_t>>(conv, Conversation_ReplyIndices) : nullptr;
        const bool open = li && li->Data && Field<int32_t>(conv, Conversation_SelectedReply) == -1;
        for (int k = open ? std::min(li->Count, 8) - 1 : -1; k >= 0; --k) if (li->Data[k] >= 0) { n = k; break; }
        if (n < 0 && word == "auto") { Log(std::string("Probe: reply auto: ") + (conv ? "no open wheel: nothing done" : "no conversation: nothing done")); return; }
        if (n >= 0) Log("Probe: reply " + word + ": the wheel's last filled position is " + std::to_string(n) + " of " + std::to_string(li->Count));
    } else {
        char* end = nullptr;
        const long v = first.empty() ? -1 : std::strtol(first.c_str(), &end, 10);
        n = (end && *end == 0 && v >= 0 && v < 16) ? static_cast<int>(v) : -1;
    }
    if (!conv || n < 0) { Log("Probe: reply <wheel position 0..5|last|auto> [queue|select] (not convinfo's reply index): " + std::string(conv ? "no reply number" : "no current conversation")); return; }
    const bool select = Lower(how) == "select";
    auto& idx = Field<TArray<int32_t>>(conv, Conversation_ReplyIndices);
    Log("Probe: reply: wheel position " + std::to_string(n) + " of " + std::to_string(idx.Data ? idx.Count : 0) +
        (idx.Data && n < idx.Count ? " = reply index " + std::to_string(idx.Data[n]) : std::string(" (no entry there)")));
    // v0.19.77 (000740: QueueReply on an NPC line, wheel [-1], crashed the host at MassEffect2.exe+0xa222e4): only an open wheel, as
    // ME3's M2 (an available reply index >= 0 at that position and m_nSelectedReply -1)
    const int32_t selected = Field<int32_t>(conv, Conversation_SelectedReply);
    if (!idx.Data || n >= idx.Count || idx.Data[n] < 0 || selected != -1) {
        Log("Probe: reply " + std::to_string(n) + ": refused, no open wheel (" + (!idx.Data || n >= idx.Count ? std::string("no entry there")
            : idx.Data[n] < 0 ? std::string("reply index -1: an NPC line") : "a pick is playing, selected " + std::to_string(selected)) + ")");
        return;
    }
    Parms::ConvReply r{ n, 0 };
    const bool called = eb.Call(conv, select ? "SelectReply" : "QueueReply", "BioConversation", &r);
    Log("Probe: reply " + std::to_string(n) + ": " + (select ? "SelectReply" : "QueueReply") + " called " + std::to_string(called) +
        ", returned " + std::to_string(r.ReturnValue) + " (convinfo now and 1.5 s later)");
    ConvInfo();
    m_replyCheckAtMs = EngineBridge::NowMs() + 1500.0;
}

// v0.19.11 (overnight Track 3 item 6, research for enemy hit reactions on clients): ME2's custom actions are the
// controller's (SdkLayout AINative_*). `react watch <s>`: every 100 ms, each living hostile's controller's
// CurrentCustomAction; a change is logged with the action's class (a hit reaction is an SFXCustomAction_DamageReaction).
// `react play <n> [tag|nearest]`: SFXAI_Core.DoCustomAction(n) on that hostile's controller (as a client's copy would
// play the host's reaction), then its CurrentCustomAction now; `react list [tag|nearest]` lists its action classes.
static std::string ActionClassName(EngineBridge& eb, AController* c, int n) {
    auto& classes = Field<TArray<UObject*>>(c, AINative_CustomActionClasses);
    if (n <= 0 || !classes.Data || n >= classes.Count || !classes.Data[n]) return "?";
    return eb.Name(classes.Data[n]);
}

void Stage1Probe::React(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    std::istringstream in(args);
    std::string what, who;
    in >> what;
    what = Lower(what);
    if (what == "watch") {
        double secs = 20.0;
        in >> secs;
        m_reactUntilMs = EngineBridge::NowMs() + std::max(1.0, secs) * 1000.0;
        m_reactNextMs = 0;
        m_reactLast.clear();
        m_reactLogs = 0;
        Log("Probe: react watch for " + std::to_string(static_cast<int>(std::max(1.0, secs))) + " s: hostiles' custom actions (shoot one)");
        return;
    }
    int n = -1;
    if (what == "play") in >> n;
    in >> who;
    APawn* p = nullptr;
    std::string how;
    if (who.empty() || Lower(who) == "nearest") {
        AActor* a = NearestHostileOrSpawn(&how);
        p = (a && eb.IsA(a, "Pawn")) ? static_cast<APawn*>(a) : nullptr;
    } else {
        p = FindPawn(who);
    }
    AController* c = p ? eb.ControllerOf(p) : nullptr;
    if (!c || !eb.IsA(c, "SFXAI_NativeBase")) {
        Log("Probe: react " + what + ": no hostile with an SFXAI controller (" + (p ? eb.NameWithNumber(p) : std::string("none")) + ")");
        return;
    }
    if (what == "list") {
        auto& classes = Field<TArray<UObject*>>(c, AINative_CustomActionClasses);
        std::string list;
        for (int i = 0; classes.Data && i < classes.Count && i < 128; ++i)
            if (classes.Data[i]) list += " " + std::to_string(i) + "=" + eb.Name(classes.Data[i]);
        Log("Probe: react list " + eb.NameWithNumber(p) + " (" + eb.Name(eb.ClassOf(c)) + "): current " +
            std::to_string(Field<uint8_t>(c, AINative_CurrentCustomAction)) + ";" + list);
        return;
    }
    if (what != "play" || n <= 0 || n > 255) { Log("Probe: react watch <s> | list [tag|nearest] | play <n> [tag|nearest]"); return; }
    const int before = Field<uint8_t>(c, AINative_CurrentCustomAction);
    Parms::DoCustomAction d{ static_cast<uint8_t>(n) };
    const bool called = eb.Call(c, "DoCustomAction", "SFXAI_Core", &d);
    const int after = Field<uint8_t>(c, AINative_CurrentCustomAction);
    Log("Probe: react play " + std::to_string(n) + " (" + ActionClassName(eb, c, n) + ") on " + eb.NameWithNumber(p) + ": DoCustomAction called " +
        std::to_string(called) + "; current custom action " + std::to_string(before) + " -> " + std::to_string(after) +
        (after == n ? " (playing)" : " (not started)"));
}

void Stage1Probe::ReactWatchTick(double now) {
    if (m_reactUntilMs <= 0) return;
    if (now > m_reactUntilMs) { m_reactUntilMs = 0; Log("Probe: react watch done"); return; }
    if (now < m_reactNextMs) return;
    m_reactNextMs = now + 100.0;
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = eb.PlayerPawn();
    if (!me) return;
    for (APawn* p : eb.CollectPawns()) {
        if (IsSquadOrPlayer(p) || PawnIsDead(p)) continue;
        AController* c = eb.ControllerOf(p);
        if (!c || !eb.IsA(c, "SFXAI_NativeBase")) continue;
        const int cur = Field<uint8_t>(c, AINative_CurrentCustomAction);
        auto it = std::find_if(m_reactLast.begin(), m_reactLast.end(), [p](const std::pair<APawn*, int>& e) { return e.first == p; });
        if (it == m_reactLast.end()) { m_reactLast.push_back({ p, cur }); continue; }
        if (it->second == cur) continue;
        it->second = cur;
        if (cur == 0 || m_reactLogs++ >= 60) continue;
        Log("Probe: react watch: " + eb.NameWithNumber(p) + " started custom action " + std::to_string(cur) + " (" + ActionClassName(eb, c, cur) + ")");
    }
}

static UObject* DamageModuleOf(APawn* p) {
    EngineBridge& eb = EngineBridge::Get();
    auto& modules = Field<TArray<UObject*>>(p, Actor_Modules);
    for (int i = 0; modules.Data && i < modules.Count && i < 32; ++i)
        if (modules.Data[i] && eb.IsA(modules.Data[i], "SFXModule_Damage")) return modules.Data[i];
    return nullptr;
}

// sethp <tag> <value> / setsh <tag> <value>: LE2 has no setters: SFXModule_Damage.CurrentHealth and the pawn's
// shield (BioPawn.GetShields) CurrentShields are written directly; hp shows what the events read back (RESEARCH_LE2 C2).
void Stage1Probe::SetPool(const std::string& args, bool shields) {
    EngineBridge& eb = EngineBridge::Get();
    std::istringstream in(args);
    std::string tag;
    float v = -1;
    in >> tag >> v;
    APawn* p = FindPawn(tag);
    const char* what = shields ? "setsh" : "sethp";
    if (!p || v < 0 || !eb.IsA(p, "BioPawn")) { Log(std::string("Probe: ") + what + " <tag> <value>: no such BioPawn / value"); return; }
    UObject* holder = nullptr;
    size_t off = 0;
    if (shields) {
        Parms::ObjectReturn s{};
        eb.Call(p, "GetShields", "BioPawn", &s);
        holder = static_cast<UObject*>(s.ReturnValue);
        if (holder && !eb.IsA(holder, "SFXShield_Base")) holder = nullptr;
        off = Shield_CurrentShields;
    } else {
        holder = DamageModuleOf(p);
        off = ModuleDamage_CurrentHealth;
    }
    if (!holder) { Log(std::string("Probe: ") + what + " " + eb.NameWithNumber(p) + ": no " + (shields ? "shield" : "SFXModule_Damage")); return; }
    const float before = Field<float>(holder, off);
    Field<float>(holder, off) = v;
    char b[120];
    snprintf(b, sizeof(b), ": %.1f -> %.1f on %s", before, v, eb.Name(eb.ClassOf(holder)));
    Log(std::string("Probe: ") + what + " " + eb.NameWithNumber(p) + b);
    Health(tag);
}

// min1 <tag> on|off: BioActorBehavior m_bMin1Health + m_bMin1HealthOverride (0x14C), what the game's Min1Health cheat sets.
void Stage1Probe::Min1(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    std::istringstream in(args);
    std::string tag, onoff;
    in >> tag >> onoff;
    APawn* p = FindPawn(tag);
    UObject* beh = (p && eb.IsA(p, "BioPawn")) ? Field<UObject*>(p, BioPawn_Behavior) : nullptr;
    if (!beh || !eb.IsA(beh, "BioActorBehavior")) { Log("Probe: min1 <tag> on|off: no BioPawn with a behavior"); return; }
    uint32_t& f = Field<uint32_t>(beh, Behavior_Flags14C);
    const uint32_t before = f;
    const uint32_t bits = Behavior_bMin1Health | Behavior_bMin1HealthOverride;
    if (Lower(onoff) == "on") f |= bits;
    else if (Lower(onoff) == "off") f &= ~bits;
    Parms::BoolReturn r{ 0 };
    const bool called = eb.Call(beh, "IsMin1Health", "BioActorBehavior", &r);
    char b[160];
    snprintf(b, sizeof(b), ": flags 0x%X -> 0x%X; IsMin1Health called %d, returned %u", before, f, called ? 1 : 0, r.ReturnValue);
    Log("Probe: min1 " + eb.NameWithNumber(p) + " " + onoff + b);
}

// v0.19.47 (QA 000597/000598/000605): invulnerable on|off: every tick, the squad (Shepard included, PortGame::SquadMembers)
// is put back to full health and shields, so a test fight can't down Shepard (min1 would: 1 health is PortRevive's
// "down") and the relay's slow steps still land before a game over. Run it on the host; clients mirror its numbers.
void Stage1Probe::Invulnerable(const std::string& args) {
    const std::string a = Lower(args);
    if (a != "on" && a != "off") { Log(std::string("Probe: invulnerable on|off (now ") + (m_invulnerable ? "on" : "off") + ")"); return; }
    m_invulnerable = a == "on";
    m_invulnerableRefills = 0;
    m_invulnerableLogMs = 0;
    Log(std::string("Probe: invulnerable ") + a + ": " + std::to_string(PortGame::SquadMembers().size()) +
        " squad pawns" + (m_invulnerable ? " held at full health and shields every tick (on the host, its own Hammerhead too)" : " left alone again"));
}

// v0.21.224 (me2-qa 003957: sethp 1 on Liara was full again 2 s later, so real enemies never killed her): fragile <tag> on|off: every
// tick a living pawn's health above 1 is written to 1 and its shields to 0 (the fields sethp and setsh write). It ends by itself when the
// pawn is down or dead, so a revive keeps the health it gives
void Stage1Probe::Fragile(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    std::istringstream in(args);
    std::string tag, onoff;
    in >> tag >> onoff;
    if (Lower(onoff) == "off" || Lower(tag) == "off") {
        Log("Probe: fragile: off" + std::string(m_fragile ? " (written " + std::to_string(m_fragileHeld) + " times)" : " already"));
        m_fragile = nullptr;
        return;
    }
    APawn* p = Lower(onoff) == "on" ? FindPawn(tag) : nullptr;
    if (!p || !eb.IsA(p, "BioPawn") || eb.IsDownOrDead(p)) { Log("Probe: fragile <tag> on|off: no living BioPawn '" + tag + "', or no on/off"); return; }
    m_fragile = p;
    m_fragileEpoch = eb.WorldEpoch();
    m_fragileHeld = 0;
    Log("Probe: fragile " + eb.NameWithNumber(p) + ": held at 1 health and no shields until it is down or dead");
    FragileTick();
}

void Stage1Probe::FragileTick() {
    if (!m_fragile) return;
    EngineBridge& eb = EngineBridge::Get();
    APawn* p = m_fragile;
    const bool gone = m_fragileEpoch != eb.WorldEpoch() || !eb.IsLiveObject(p) || eb.IsPendingKill(p);
    if (gone || eb.IsDownOrDead(p)) {
        Log("Probe: fragile " + (gone ? std::string("(the pawn is gone)") : eb.NameWithNumber(p) + " is down or dead") + ": off, written " + std::to_string(m_fragileHeld) + " times");
        m_fragile = nullptr;
        return;
    }
    UObject* dmg = DamageModuleOf(p);
    if (dmg && Field<float>(dmg, ModuleDamage_CurrentHealth) > 1.0f) { Field<float>(dmg, ModuleDamage_CurrentHealth) = 1.0f; ++m_fragileHeld; }
    Parms::ObjectReturn s{};
    eb.Call(p, "GetShields", "BioPawn", &s);
    UObject* sh = static_cast<UObject*>(s.ReturnValue);
    if (sh && eb.IsA(sh, "SFXShield_Base") && Field<float>(sh, Shield_CurrentShields) > 0.0f) Field<float>(sh, Shield_CurrentShields) = 0.0f;
}

void Stage1Probe::InvulnerableTick(double now) {
    if (!m_invulnerable) return;
    EngineBridge& eb = EngineBridge::Get();
    HammerLE2::RefillHostVehicle(now);   // v0.21.100 (002704): the host's own Hammerhead too
    for (APawn* p : PortGame::SquadMembers()) {
        if (eb.IsDead(p)) continue;
        const float h = eb.GetHealth(p), hMax = eb.GetMaxHealth(p), s = eb.GetShields(p), sMax = eb.GetMaxShields(p);
        if (h <= 0.0f) continue;   // 000618: the game over's Shepard (health 0, not yet flagged dead) stays dead
        bool refilled = false;
        if (h >= 0 && hMax > 0 && h < hMax) { eb.SetHealth(p, hMax); refilled = true; }
        if (s >= 0 && sMax > 0 && s < sMax) { eb.SetShields(p, sMax); refilled = true; }
        if (!refilled) continue;
        ++m_invulnerableRefills;
        if (now - m_invulnerableLogMs >= 2000.0) {
            m_invulnerableLogMs = now;
            char b[200];
            snprintf(b, sizeof(b), "Probe: invulnerable: %s refilled from %.0f/%.0f health, %.0f/%.0f shields (%d refills so far)",
                     eb.NameWithNumber(p).c_str(), h, hMax, s, sMax, m_invulnerableRefills);
            Log(b);
        }
    }
}

// state <tag>: the pawn's and its controller's state (Downed?), IsDead, health (RESEARCH_LE2 C4/C5).
void Stage1Probe::PawnState(const std::string& tag) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* p = FindPawn(tag);
    if (!p) { Log("Probe: state " + tag + ": no such pawn"); return; }
    AController* c = eb.ControllerOf(p);
    Parms::FloatReturn hp{ -1 };
    if (eb.IsA(p, "BioPawn")) eb.Call(p, "GetCurrentHealth", "BioPawn", &hp);
    Parms::IsInCombat ic{ 0, 0 };
    if (c) eb.Call(c, "IsInCombat", "Controller", &ic);
    char b[160];
    snprintf(b, sizeof(b), ", IsDead %d, bIsDead flag %d, health %.1f, in combat %u", PawnIsDead(p) ? 1 : 0,
             eb.IsA(p, "BioPawn") && (Field<uint32_t>(p, BioPawn_FlagsA94) & BioPawn_bIsDead) ? 1 : 0, hp.ReturnValue, ic.ReturnValue);
    Log("Probe: state " + eb.NameWithNumber(p) + ": pawn state " + StateOf(p) + ", controller " +
        (c ? eb.NameWithNumber(c) + " (" + eb.Name(eb.ClassOf(c)) + ") state " + StateOf(c) : std::string("None")) + b);
}

// revive <tag>: SFXPawn_Henchman.Revive(Shepard) (script: Resurrect(1.0, FALSE); only does something while IsDead).
void Stage1Probe::Revive(const std::string& tag) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* p = FindPawn(tag);
    if (!p || !eb.IsA(p, "SFXPawn_Henchman")) { Log("Probe: revive " + tag + ": no SFXPawn_Henchman"); return; }
    PawnState(tag);
    Parms::Revive r{ eb.PlayerPawn() };
    const bool called = eb.Call(p, "Revive", "SFXPawn_Henchman", &r);
    Log("Probe: revive " + eb.NameWithNumber(p) + ": called " + std::to_string(called));
    PawnState(tag);
}

// possess <tag> [raw] / handback: the ME3 client's way (RESEARCH_LE2 B6). ME3's SquadManager switches the squadmate's AI
// off (EnableAI(false, 64)) before PlayerController.Possess and back on after the hand-back; v0.16.8's first probe didn't,
// and ME2 crashed within seconds both times (MassEffect2.exe+0x9c408f, null +0x5dc: a Pawn flag word read through a null
// pawn, probably the AI controller left without one). 'raw' skips the AI switch (reproduces the crash).
void Stage1Probe::Possess(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    std::istringstream in(args);
    std::string tag, mode;
    in >> tag >> mode;
    APawn* p = FindPawn(tag);
    APawn* shep = FindPawn("shepard");
    if (!p || p == shep) { Log("Probe: possess " + tag + ": no such squadmate"); return; }
    m_possessed = p;
    m_possessedAI = eb.ControllerOf(p);
    std::string aiNote = "AI left on (raw)";
    if (Lower(mode) != "raw" && m_possessedAI && eb.IsA(m_possessedAI, "SFXAI_NativeBase")) {
        Parms::EnableAI e{ 0u, AIRequester_Coop, 0 };
        const bool called = eb.Call(m_possessedAI, "EnableAI", "SFXAI_NativeBase", &e);
        aiNote = "EnableAI(false, 64) called " + std::to_string(called) + ", m_nEnabledFlags " + std::to_string(Field<int32_t>(m_possessedAI, SFXAI_EnabledFlags)) +
                 ", state " + StateOf(m_possessedAI);
    }
    Log("Probe: possess " + eb.NameWithNumber(p) + ": " + aiNote);
    const bool ok = eb.PossessWithPlayerController(p);
    Log("Probe: possess " + eb.NameWithNumber(p) + ": " + (ok ? "OK" : "FAILED") + "; its AI controller was " +
        (m_possessedAI ? eb.NameWithNumber(m_possessedAI) : std::string("None")) + "; Shepard's controller now " +
        (shep && eb.ControllerOf(shep) ? eb.NameWithNumber(eb.ControllerOf(shep)) : std::string("None")) + "; view target " +
        (eb.GetViewTarget() ? eb.NameWithNumber(eb.GetViewTarget()) : std::string("None")));
}

void Stage1Probe::HandBack() {
    EngineBridge& eb = EngineBridge::Get();
    APawn* shep = FindPawn("shepard");
    if (!shep || !m_possessed) { Log("Probe: handback: nothing possessed"); return; }
    const bool okShep = eb.PossessWithPlayerController(shep);
    bool okAI = false;
    if (m_possessedAI && !eb.IsPendingKill(m_possessedAI)) {
        okAI = eb.PossessWithController(m_possessedAI, m_possessed);
        if (eb.IsA(m_possessedAI, "SFXAI_NativeBase")) {        // v0.16.8: back on (a no-op if possess was 'raw')
            Parms::EnableAI e{ 1u, AIRequester_Coop, 0 };
            eb.Call(m_possessedAI, "EnableAI", "SFXAI_NativeBase", &e);
        }
    }
    Log("Probe: handback: Shepard " + std::string(okShep ? "OK" : "FAILED") + ", " + eb.NameWithNumber(m_possessed) + " back to " +
        (m_possessedAI ? eb.NameWithNumber(m_possessedAI) : std::string("None")) + ": " + (okAI ? "OK" : "FAILED") + " (controller now " +
        (eb.ControllerOf(m_possessed) ? eb.NameWithNumber(eb.ControllerOf(m_possessed)) : std::string("None")) + ")");
    m_possessed = nullptr;
    m_possessedAI = nullptr;
}

// henchrecords: FHenchmanSaveRecord arrays on SFXEngine (live) and on the current save (RESEARCH_LE2 G2), stride checked.
void Stage1Probe::HenchRecords() {
    EngineBridge& eb = EngineBridge::Get();
    struct Src { const char* what; UObject* obj; size_t off; };
    const Src srcs[] = { { "SFXEngine", eb.SfxEngine(), SFXEngine_HenchmanRecords },
                         { "CurrentSaveGame", eb.CurrentSaveGame(), SaveGame_HenchmanRecords } };
    for (const Src& s : srcs) {
        if (!s.obj) { Log(std::string("Probe: henchrecords: no ") + s.what); continue; }
        auto& arr = Field<TArray<uint8_t>>(s.obj, s.off);
        if (!arr.Data || arr.Count <= 0 || arr.Count > 32) { Log(std::string("Probe: henchrecords: ") + s.what + ": " + std::to_string(arr.Count) + " records"); continue; }
        size_t stride = 0;
        for (size_t st : { HenchRecord_Stride, size_t(0xDE) }) {
            bool ok = true;
            for (int i = 0; i < arr.Count && ok; ++i) {
                const FNameRaw t = *reinterpret_cast<const FNameRaw*>(arr.Data + i * st + HenchRecord_Tag);
                ok = (t.Index >> 29) < 8 && t.Number >= 0 && t.Number < 1000 && !eb.FNameToString(t).empty();
            }
            if (ok) { stride = st; break; }
        }
        if (!stride) { Log(std::string("Probe: henchrecords: ") + s.what + ": " + std::to_string(arr.Count) + " records, tags unreadable"); continue; }
        for (int i = 0; i < arr.Count; ++i) {
            const uint8_t* r = arr.Data + i * stride;
            const FNameRaw* w = reinterpret_cast<const FNameRaw*>(r + HenchRecord_LoadoutWeapons);
            Log(std::string("Probe: henchrecords: ") + s.what + " " + std::to_string(i) + ": " +
                eb.FNameToString(*reinterpret_cast<const FNameRaw*>(r + HenchRecord_Tag)) + " level " +
                std::to_string(*reinterpret_cast<const int32_t*>(r + HenchRecord_CharacterLevel)) + ", talent points " +
                std::to_string(*reinterpret_cast<const int32_t*>(r + HenchRecord_TalentPoints)) + ", powers " +
                std::to_string(reinterpret_cast<const TArray<uint8_t>*>(r + HenchRecord_Powers)->Count) + ", weapons " +
                eb.FNameToString(w[0]) + " / " + eb.FNameToString(w[1]));
            // v0.21.16 (001502): each power's rank in this record
            const auto* pw = reinterpret_cast<const TArray<uint8_t>*>(r + HenchRecord_Powers);
            std::string ranks;
            for (int k = 0; pw->Data && k < pw->Count && k < 12; ++k) {
                const uint8_t* pr = pw->Data + static_cast<size_t>(k) * PowerRecord_Size;
                ranks += (ranks.empty() ? "" : ", ") + eb.FNameToString(*reinterpret_cast<const FNameRaw*>(pr + PowerRecord_PowerName)) + " " +
                         std::to_string(static_cast<int>(*reinterpret_cast<const float*>(pr + PowerRecord_CurrentRank) + 0.01f));
            }
            if (!ranks.empty()) Log(std::string("Probe: henchrecords: ") + s.what + " " + std::to_string(i) + " powers: " + ranks);
        }
        Log(std::string("Probe: henchrecords: ") + s.what + ": " + std::to_string(arr.Count) + " records, stride " + Hex(stride));
    }
}

// door <name|path|nearest> open|close [instant]: SFXDoor.SetDoorState(1 Open / 0 Closed, Shepard, bInstant) (RESEARCH_LE2 G3).
void Stage1Probe::Door(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    std::istringstream in(args);
    std::string what, how, instant;
    in >> what >> how >> instant;
    UClass* door = eb.FindClass("SFXDoor");
    APawn* me = eb.PlayerPawn();
    UObject* d = nullptr;
    if (Lower(what) == "nearest" && me && door) {
        float best = 1e12f;
        TArray<UObject*>* objs = eb.GObjects();
        for (int32_t i = 0; objs && i < objs->Count; ++i) {
            UObject* o = objs->Data[i];
            if (!o || !eb.IsA(o, door) || eb.IsPendingKill(o) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
            if (Field<UObject*>(o, Actor_WorldInfo) != eb.WorldInfo()) continue;
            const float dd = (eb.Location(o) - eb.Location(me)).SizeSquared();
            if (dd < best) { best = dd; d = o; }
        }
    } else if (!what.empty()) {
        d = FindActor(what, nullptr);
    }
    const std::string h = Lower(how);
    if (!d || !eb.IsA(d, door) || (h != "open" && h != "close" && h != "use")) { Log("Probe: door <name|path|nearest> open|close|use [instant]: no such SFXDoor / action"); return; }
    const uint8_t before = Field<uint8_t>(d, Door_CurrentDoorState);
    // v0.21.186 (me2-qa 003542: 'open' fired the door's SFXSeqEvt_SFXDoorInteraction 'Opened', but Kasumi's security room listens on
    // 'UsedWhenHackable', the player's press on a bypass door, which starts its Kismet bypass game): 'use' is that press,
    // SFXDoor.OnUse(Shepard) -> TriggerInteraction(User) (SFXGame.txt #23786/#23809). 'skillgame win' then ends the bypass game.
    if (h == "use") {
        Parms::DoorOnUse u{};
        u.User = me;
        const bool called = me && eb.Call(d, "OnUse", "SFXDoor", &u);
        Log("Probe: door " + eb.FullPath(d) + " use: state " + std::to_string(before) + ", OnUse called " + std::to_string(called) +
            ", state now " + std::to_string(Field<uint8_t>(d, Door_CurrentDoorState)));
        return;
    }
    Parms::SetDoorState s{};
    s.ToState = h == "open" ? 1 : 0;
    s.User = me;
    s.bInstantTransition = Lower(instant) == "instant" ? 1u : 0u;
    const bool called = eb.Call(d, "SetDoorState", "SFXDoor", &s);
    Log("Probe: door " + eb.FullPath(d) + " " + h + ": state " + std::to_string(before) + ", SetDoorState called " + std::to_string(called) +
        ", state now " + std::to_string(Field<uint8_t>(d, Door_CurrentDoorState)) + " (again 2 s later)");
    m_doorCheck = d;
    m_doorCheckEpoch = eb.WorldEpoch();
    m_doorCheckAtMs = EngineBridge::NowMs() + 2000.0;
}

// v0.21.186 (me2-qa 003542): skillgame win [resources] | fail | cancel: every running BioSeqAct_SkillGame_Base op (bActive: the
// bypass or hack game it opened is waiting) gets OnSuccess(resources) / OnFailure / OnCancel, the natives the game's own
// screen calls when it ends (SFXGame.txt #17187-#17200). 'list' only names them.
void Stage1Probe::SkillGame(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    std::istringstream in(args);
    std::string what;
    int resources = 0;
    in >> what >> resources;
    what = Lower(what);
    if (what != "win" && what != "fail" && what != "cancel" && what != "list") { Log("Probe: skillgame win [resources] | fail | cancel | list"); return; }
    UClass* cls = eb.FindClass("BioSeqAct_SkillGame_Base");
    TArray<UObject*>* objs = eb.GObjects();
    if (!cls || !objs) { Log("Probe: skillgame: no BioSeqAct_SkillGame_Base class / objects"); return; }
    int seen = 0, running = 0;
    for (int32_t i = 0; i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !eb.IsA(o, cls) || eb.IsPendingKill(o) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        ++seen;
        if (!(Field<uint32_t>(o, SeqOp_Flags) & SeqOp_bActive)) continue;
        ++running;
        if (what == "list") { Log("Probe: skillgame: running " + eb.FullPath(o, 12) + " (" + eb.Name(eb.ClassOf(o)) + ")"); continue; }
        bool called = false;
        if (what == "win") {
            Parms::SkillGameSuccess s{ resources };
            called = eb.Call(o, "OnSuccess", "BioSeqAct_SkillGame_Base", &s);
        } else {
            called = eb.Call(o, what == "fail" ? "OnFailure" : "OnCancel", "BioSeqAct_SkillGame_Base", nullptr);
        }
        Log("Probe: skillgame " + what + ": " + eb.FullPath(o, 12) + " (" + eb.Name(eb.ClassOf(o)) + "): " + (called ? "called" : "NOT found") +
            ", still running " + std::to_string((Field<uint32_t>(o, SeqOp_Flags) & SeqOp_bActive) != 0));
    }
    Log("Probe: skillgame " + what + ": " + std::to_string(running) + " running of " + std::to_string(seen) + " skill-game op(s)");
}

// kismetwatch [on|off]: every SeqEvent_Used of this world; each trigger (TriggerCount change) is logged with its
// originator, instigator and parent sequence (RESEARCH_LE2 G5). Objects are re-checked by GObjects slot (streamed-out
// levels free theirs) and re-scanned every 5 s.
void Stage1Probe::KismetScan() {
    EngineBridge& eb = EngineBridge::Get();
    UClass* used = eb.FindClass("SeqEvent_Used");
    TArray<UObject*>* objs = eb.GObjects();
    if (!used || !objs) return;
    std::vector<UsedEvent> next;
    for (int32_t i = 0; i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !eb.IsA(o, used) || eb.IsPendingKill(o) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        if (!Field<UObject*>(o, SeqObj_ParentSequence)) continue;
        int32_t count = Field<int32_t>(o, SeqEvent_TriggerCount);
        for (const UsedEvent& u : m_usedEvents) if (u.evt == o && u.slot == i) { count = u.count; break; }   // keep the last seen count
        next.push_back({ o, i, count });
    }
    if (next.size() != m_usedEvents.size()) Log("Probe: kismetwatch: watching " + std::to_string(next.size()) + " SeqEvent_Used events");
    m_usedEvents.swap(next);
}

// v0.21.104 (me2-qa n18b, 002743: the client's own Omega chain always won the race, so .102's respawn-factory request fill never
// ran): the input links of every Kismet op whose path holds one of the filters are switched off (bDisabled, as .99's spawner hold
// did), rechecked every second, since the op's level may stream in later. For tests only: nothing switches them back on until
// the world changes. PortScenes' starts of the host's runs go through ForceActivateInput, not these links.
void Stage1Probe::OpsOffTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (m_opsOff.empty() || now < m_opsOffScanAtMs || !eb.WorldSettled()) return;
    m_opsOffScanAtMs = now + 1000.0;
    if (eb.WorldEpoch() != m_opsOffEpoch) { m_opsOffEpoch = eb.WorldEpoch(); m_opsOffDone.clear(); }
    TArray<UObject*>* objs = eb.GObjects();
    UClass* opCls = eb.FindClass("SequenceOp");
    if (!objs || !objs->Data || !opCls) return;
    for (int32_t i = 0; i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !eb.IsA(o, opCls) || eb.IsPendingKill(o)) continue;
        bool done = false;
        for (const auto& d : m_opsOffDone) if (d.first == o && d.second == i) { done = true; break; }
        if (done) continue;
        std::string path = eb.FullPath(o, 12);
        std::string low = Lower(path);
        bool match = false;
        for (const std::string& f : m_opsOff) if (low.find(f) != std::string::npos) { match = true; break; }
        if (!match) continue;
        auto& ins = Field<TArray<uint8_t>>(o, SeqOp_InputLinks);
        int n = 0;
        for (int k = 0; ins.Data && k < ins.Count && k < 32; ++k) {
            uint32_t& fl = Field<uint32_t>(ins.Data + static_cast<size_t>(k) * SeqInputLink_Stride, SeqInputLink_Flags);
            if (!(fl & SeqInputLink_bDisabled)) { fl |= SeqInputLink_bDisabled; ++n; }
        }
        m_opsOffDone.push_back({ o, i });
        Log("Probe: opsoff: " + path + " (" + eb.Name(eb.ClassOf(o)) + "): " + std::to_string(n) + " input link(s) switched off");
    }
}

void Stage1Probe::KismetPoll() {
    EngineBridge& eb = EngineBridge::Get();
    TArray<UObject*>* objs = eb.GObjects();
    UClass* used = eb.FindClass("SeqEvent_Used");
    for (UsedEvent& u : m_usedEvents) {
        if (!u.evt) continue;
        if (!objs || u.slot >= objs->Count || objs->Data[u.slot] != u.evt || eb.IsPendingKill(u.evt) || !eb.IsA(u.evt, used)) { u.evt = nullptr; continue; }
        const int32_t c = Field<int32_t>(u.evt, SeqEvent_TriggerCount);
        if (c == u.count) continue;
        UObject* orig = Field<UObject*>(u.evt, SeqEvent_Originator);
        UObject* inst = Field<UObject*>(u.evt, SeqEvent_Instigator);
        UObject* parent = Field<UObject*>(u.evt, SeqObj_ParentSequence);
        Log("Probe: kismetwatch: " + eb.FullPath(u.evt, 12) + " fired (count " + std::to_string(u.count) + " -> " + std::to_string(c) +
            "), originator " + (orig ? eb.NameWithNumber(orig) + " (" + eb.Name(eb.ClassOf(orig)) + ")" : std::string("None")) +
            ", instigator " + (inst ? eb.NameWithNumber(inst) + " (" + eb.Name(eb.ClassOf(inst)) + ")" : std::string("None")) +
            ", sequence " + (parent ? eb.NameWithNumber(parent) : std::string("None")) + ", enabled " +
            std::to_string(Field<uint32_t>(u.evt, SeqEvent_Flags) & SeqEvent_bEnabled));
        u.count = c;
    }
}

static void SlowLoadArm(const std::string& arg);   // v0.21.272, below
void Stage1Probe::Run(const std::string& line) {
    EngineBridge& eb = EngineBridge::Get();
    const size_t sp = line.find(' ');
    const std::string cmd = Lower(line.substr(0, sp));
    std::string arg = sp == std::string::npos ? "" : line.substr(sp + 1);
    const size_t a = arg.find_first_not_of(' ');
    arg = a == std::string::npos ? "" : arg.substr(a);
    Log("Probe (ME2): command file: " + line);
    if (cmd == "help") {
        Log("Probe (ME2): globals | threads [s] | nativeinfo <Owner.Function> | mode | dumppawns | dumpsquad | streaming [filter] | v0.21.28: streaming show|hide|load <level> [keep] (v0.21.30) | streaming keep off | "
            "tp [units] | hp [tag] | aioff <tag> | aion <tag> | pausewatch [on|off] | convwatch [on|off] | convinfo | "
            "functrace <s> [filter] | saveinfo | loadsave <career> <file> | v0.21.97: open <map> | savenew [career] | quit [force] | v0.16.2: nopause [on|off] | clock [s] | "
            "powers [tag] | cast <tag> <power|any> [target|nearest] | doors | plot <bool id> | enemies | keybinds [filter] | "
            "v0.19.32: powerwheel [dump|setup|bind|try <variant>|hold open|always|off|open <s 3..300>|squad|order <power>|keys on|off] | v0.19.11: react watch <s> | list [tag|nearest] | play <n> [tag|nearest] | "
            "v0.16.8: goto <nearest|tag|name|path|factory> [units] | v0.21.28: shoot <nearest|tag|name|path> [ms] [height] | fight | reply <wheel position> [queue|select] | sethp <tag> <v> | setsh <tag> <v> | "
            "min1 <tag> on|off | invulnerable on|off | state <tag> | revive <tag> | possess <tag> [raw] | handback | henchrecords | "
            "door <name|nearest> open|close [instant] | kismetwatch [on|off] | v0.21.104: opsoff <path filter>|clear");
    } else if (cmd == "globals") Globals();
    else if (cmd == "opsoff") {   // v0.21.104 (n18b)
        const std::string f = Lower(arg);
        if (f.empty() || f == "clear") { m_opsOff.clear(); m_opsOffDone.clear(); Log("Probe: opsoff: no filters (ops already switched off stay off until the world changes)"); }
        else if (f.size() < 6) Log("Probe: opsoff: the filter is too short: " + f);
        else { m_opsOff.push_back(f); m_opsOffScanAtMs = 0; Log("Probe: opsoff: Kismet ops whose path holds '" + f + "' get their inputs switched off, checked every second"); }
    }
    else if (cmd == "powerwheel") PowerWheelRoute::Probe(arg);   // v0.19.25 (item 7)
    else if (cmd == "squadmenu") PortSquadMenuProbe(arg);   // v0.21.13 (B3): the squad menu by probe (Port/PortUI.cpp)
    else if (cmd == "store") StoreCredits::Probe(arg);          // v0.19.59 (P58-1)
    else if (cmd == "physics") BackportLE2::ProbePhysics(arg);  // v0.19.67 (P67-2)
    else if (cmd == "camstate") BackportLE2::ProbeCamState(arg); // v0.19.67 (P67-3)
    else if (cmd == "endgame") BackportLE2::ProbeEndGame(arg);   // v0.19.68 (P68-2)
    else if (cmd == "briefings") BackportLE2::ProbeBriefings();  // v0.19.68 (P68-1)
    else if (cmd == "threads") {
        const double s = arg.empty() ? 5.0 : std::max(1.0, std::atof(arg.c_str()));
        m_threadsStartMs = EngineBridge::NowMs();
        m_threadsUntilMs = m_threadsStartMs + s * 1000.0;
        m_threadsTicks = 0;
        Log("Probe: threads: game thread tid " + std::to_string(GetCurrentThreadId()) + "; counting ticks for " +
            std::to_string(static_cast<int>(s)) + " s (the render thread id is in the 'ImGui overlay ready' line)");
    }
    else if (cmd == "nativeinfo") NativeInfo(arg);
    else if (cmd == "mode") {
        const int m = eb.CurrentGameMode();
        Log("Probe: mode " + std::to_string(m) + " (" + ModeName(m) + "), map " + eb.MapName());
    }
    else if (cmd == "dumppawns") eb.DumpPawnsToLog();
    else if (cmd == "dumpsquad") DumpSquad();
    else if (cmd == "streaming") Streaming(arg);
    else if (cmd == "tp") Teleport(arg.empty() ? 200.0f : static_cast<float>(std::atof(arg.c_str())));
    else if (cmd == "hp") Health(arg);
    else if (cmd == "aioff" || cmd == "aion") SetAI(arg, cmd == "aion");
    else if (cmd == "pausewatch") {
        m_pauseWatch = Lower(arg) != "off";
        m_lastPause = -1;
        Log(std::string("Probe: pausewatch ") + (m_pauseWatch ? "on" : "off"));
    }
    else if (cmd == "convwatch") {
        m_convWatch = Lower(arg) != "off";
        m_lastConv = nullptr;
        m_lastEntry = m_lastSelected = m_lastReply = -99;
        eb.SetPeWatch(m_convWatch);   // also log the conversation-related events the hook sees
        Log(std::string("Probe: convwatch ") + (m_convWatch ? "on" : "off"));
    }
    else if (cmd == "convinfo") ConvInfo();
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
    else if (cmd == "open") OpenMap(arg);       // v0.21.97 (A4)
    else if (cmd == "savenew") SaveNew(arg);    // v0.21.97 (A4): [career] must be the current one
    else if (cmd == "loadsave") {
        const size_t s2 = arg.find(' ');
        if (s2 == std::string::npos) { Log("Probe: loadsave <career> <file>"); return; }
        const bool ok = eb.LoadSaveFile(arg.substr(0, s2), arg.substr(s2 + 1));
        Log(std::string("Probe: loadsave -> ") + (ok ? "called" : "FAILED"));
        if (ok) { m_loadCheckAtMs = EngineBridge::NowMs() + 20000.0; m_loadCheckEpoch = eb.WorldEpoch(); m_loadCheckFile = arg.substr(s2 + 1); }
    }
    else if (cmd == "nopause") {
        m_noPause = Lower(arg) != "off";
        m_noPauseCleared = 0;
        Log(std::string("Probe: nopause ") + (m_noPause ? "on: bPlayersOnly and the focus-loss pause are cleared every tick" : "off"));
    }
    else if (cmd == "clock") {
        UObject* wi = eb.WorldInfo();
        if (!wi) { Log("Probe: clock: no world"); return; }
        const double s = arg.empty() ? 2.0 : std::max(0.5, std::atof(arg.c_str()));
        m_clockGame0 = Field<float>(wi, WorldInfo_TimeSeconds);
        m_clockReal0 = Field<float>(wi, WorldInfo_RealTimeSeconds);
        m_clockUntilMs = EngineBridge::NowMs() + s * 1000.0;
        Log("Probe: clock: game time " + std::to_string(m_clockGame0) + ", real " + std::to_string(m_clockReal0) + ", dilation " +
            std::to_string(Field<float>(wi, WorldInfo_TimeDilation)));
    }
    else if (cmd == "powers") Powers(arg);
    else if (cmd == "rankhelper") RankHelper(arg);
    else if (cmd == "talentpoints") TalentPoints(arg);
    else if (cmd == "grantxp") GrantXP(arg);   // v0.21.15 (B315-2: a level-up the game's way)
    else if (cmd == "cast") Cast(arg);
    else if (cmd == "doors") Doors();
    else if (cmd == "plot" && Lower(arg) == "scan") {   // the first set bits of the raw table, each checked with GetBool
        UObject* wi = eb.WorldInfo();
        UObject* table = (wi && eb.IsA(wi, "BioWorldInfo")) ? Field<UObject*>(wi, BioWorldInfo_GlobalVariables) : nullptr;
        auto* bits = table ? &Field<TArray<int32_t>>(table, GlobalVars_BoolVariables) : nullptr;
        int found = 0;
        for (int w = 0; bits && bits->Data && w < bits->Count && found < 8; ++w)
            for (int b = 0; b < 32 && found < 8; ++b)
                if ((bits->Data[w] >> b) & 1) { Plot(w * 32 + b); ++found; }
        if (!found) Log("Probe: plot scan: no set bit found");
    }
    else if (cmd == "plot") Plot(std::atoi(arg.c_str()));
    else if (cmd == "enemies") Enemies();
    else if (cmd == "keybinds") Keybinds(arg);
    else if (cmd == "goto") Goto(arg);
    else if (cmd == "face") Face(arg);
    else if (cmd == "shoot") Shoot(arg);   // v0.21.28 (automation item 3)
    else if (cmd == "weapon") Weapon(arg);   // v0.21.62
    else if (cmd == "fight") Fight(arg);
    else if (cmd == "reply") Reply(arg);
    else if (cmd == "react") React(arg);   // v0.19.11 (Track 3 item 6 research)
    else if (cmd == "animwatch") AnimWatch(arg);   // v0.19.96 (REVIEW O2)
    else if (cmd == "hammer") HammerWatch(arg);    // v0.19.114 (the Hammerhead gunner, research)
    else if (cmd == "shepbody") ShepBody(arg);     // v0.21.119 (a second Shepard body, research)
    else if (cmd == "gamemodes") {   // v0.21.177 (me2-qa 003445: mode 7 stayed with every GUI panel removed)
        // `gamemodes`: the game mode manager's modes (index, class, active, priority) and CurrentMode.
        // `gamemodes disable <n>`: SFXGameModeManager.DisableMode(n) (ME2 dump SFXGame.txt #20101: deactivates it, then UpdateCurrentMode)
        EngineBridge& eb = EngineBridge::Get();
        std::istringstream ss(arg);
        std::string verb; int which = -1;
        ss >> verb >> which;
        UObject* pc = eb.PC();
        UObject* mgr = pc && eb.IsLiveObject(pc) && eb.IsA(pc, "BioPlayerController") ? Field<UObject*>(pc, BioPC_GameModeManager2) : nullptr;
        if (!mgr || !eb.IsLiveObject(mgr)) { Log("Probe: gamemodes: no game mode manager"); }
        else {
            auto list = [&](const char* when) {
                auto& modes = Field<TArray<UObject*>>(mgr, GameModeMgr_Modes);
                std::string s;
                for (int k = 0; modes.Data && k < modes.Count && k < 24; ++k) {
                    UObject* m = modes.Data[k];
                    if (!m || !eb.IsLiveObject(m)) continue;
                    const bool act = (Field<uint32_t>(m, GameModeBase_Flags) & GameModeBase_bIsActive) != 0;
                    s += " [" + std::to_string(k) + "] " + eb.Name(eb.ClassOf(m)) + (act ? " ACTIVE" : "") + " p" + std::to_string(Field<uint8_t>(m, GameModeBase_Priority)) + ";";
                }
                Log(std::string("Probe: gamemodes ") + when + ": current " + std::to_string(Field<uint8_t>(mgr, GameModeMgr_CurrentMode)) + ":" + s);
            };
            list("now");
            if (Lower(verb) == "disable" && which >= 0 && which < 24) {
                Parms::GameModeChange g{};
                g.Mode = static_cast<uint8_t>(which);
                const bool ok = eb.Call(mgr, "DisableMode", "SFXGameModeManager", &g);
                Log("Probe: gamemodes disable " + std::to_string(which) + ": DisableMode " + (ok ? "called" : "FAILED"));
                list("after");
            }
        }
    }
    else if (cmd == "guipanels") {   // v0.21.175 (me2-qa 003438: EndGm2 stayed in GUI mode 7 with nothing drawn)
        // `guipanels`: the GUI manager's m_lstPanels: each panel's tag and handler class, the focus panel marked.
        // `guipanels remove <n>`: BioSFManager.RemovePanel (ME2 dump Engine.txt #8322, native) on the n-th listed panel
        EngineBridge& eb = EngineBridge::Get();
        std::istringstream ss(arg);
        std::string verb; int which = -1;
        ss >> verb >> which;
        UObject* pc = eb.PC();
        Parms::ObjectReturn r{};
        UObject* gui = (pc && eb.IsLiveObject(pc) && eb.Call(pc, "GetScaleFormManager", "PlayerController", &r)) ? static_cast<UObject*>(r.ReturnValue) : nullptr;
        if (!gui || !eb.IsLiveObject(gui) || !eb.IsA(gui, "BioSFManager")) { Log("Probe: guipanels: no GUI manager"); }
        else {
            auto& panels = Field<TArray<UObject*>>(gui, SFManager_Panels);
            UObject* focus = Field<UObject*>(gui, SFManager_FocusPanel);
            const int count = panels.Data ? panels.Count : 0;
            Log("Probe: guipanels: " + std::to_string(count) + " panel(s), game mode " + std::to_string(eb.CurrentGameMode()));
            UObject* target = nullptr;
            for (int k = 0; k < count && k < 32; ++k) {
                UObject* pn = panels.Data[k];
                if (!pn || !eb.IsLiveObject(pn)) { Log("Probe: guipanels: [" + std::to_string(k) + "] dead"); continue; }
                Parms::ObjectReturn h{};
                UObject* hd = eb.Call(pn, "GetDefaultHandler", "BioSFPanel", &h) ? static_cast<UObject*>(h.ReturnValue) : nullptr;
                FNameRaw tag{};
                memcpy(&tag, reinterpret_cast<const uint8_t*>(pn) + SFPanel_Tag, sizeof(tag));
                Log("Probe: guipanels: [" + std::to_string(k) + "] " + eb.NameWithNumber(pn) + " tag " + eb.FNameToString(tag) + ", handler " +
                    (hd && eb.IsLiveObject(hd) ? eb.NameWithNumber(hd) : std::string("none")) + (pn == focus ? " (focus)" : ""));
                if (k == which) target = pn;
            }
            if (Lower(verb) == "remove") {
                Parms::RemovePanel rp{ target, 0u, 0u };
                const bool ok = target && eb.Call(gui, "RemovePanel", "BioSFManager", &rp);
                Log("Probe: guipanels remove " + std::to_string(which) + ": " + (!target ? std::string("no such panel") :
                    std::string(ok ? "RemovePanel returned " + std::to_string(rp.ReturnValue) : "the call FAILED")) +
                    "; game mode now " + std::to_string(eb.CurrentGameMode()));
            }
        }
    }
    else if (cmd == "loadoutgui") {   // v0.21.172 (me2-qa 003423: the host's Squad Weapons screen on EndGm2 took no click)
        // SFXSeqAct_ChooseLoadout: `loadoutgui close` calls its CharacterMenuHandler(0, 0), the screen's own close (as a client's
        // ClientLoadoutCloseTick does), on every running one
        EngineBridge& eb = EngineBridge::Get();
        UClass* cls = eb.FindClass("SFXSeqAct_ChooseLoadout");
        TArray<UObject*>* objs = eb.GObjects();
        int found = 0, closed = 0;
        for (int i = 0; cls && objs && objs->Data && i < objs->Count; ++i) {
            UObject* o = objs->Data[i];
            if (!o || !eb.IsA(o, cls) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
            if (!(Field<uint32_t>(o, SeqOp_Flags) & 0x1u)) continue;
            ++found;
            bool ok = false;
            if (arg == "close") { Parms::ChooseLoadoutMenu p{ 0u, 0 }; ok = eb.Call(o, "CharacterMenuHandler", "SFXSeqAct_ChooseLoadoutBase", &p); if (ok) ++closed; }
            Log("Probe: loadoutgui: " + eb.FullPath(o, 8) + " (running)" + (arg == "close" ? (ok ? ": closed" : ": the close FAILED") : ""));
        }
        Log("Probe: loadoutgui " + arg + ": " + std::to_string(found) + " running, " + std::to_string(closed) + " closed" + (cls ? "" : " (class not loaded)"));
    }
    else if (cmd == "optionsgui" || cmd == "recordgui") {   // v0.21.162 (me2-qa 003377-003384: the prologue's new-game Options screen took no click or key)
        // SFXSeqAct_ShowOptionsGUI (ME2 dump SFXGame.txt #30010-#30019): its Continue ends in onScreenClosed (m_bIsFinished); UpdateOp
        // then fires Out 0 and Deactivated closes the panel. `optionsgui continue` does that for every running one.
        // v0.21.168 (me2-qa 003401/003405: the mission start's squad Powers screen, Show_Squad_Level_Weapons, took no click): `recordgui
        // continue` does the same for SFXSeqAct_ShowCharacterRecordGUI (#29992-#30001: onScreenClosed, then Deactivated removes the
        // 'CharacterRecord' panel); points not spent stay unspent
        EngineBridge& eb = EngineBridge::Get();
        const char* opClass = cmd == "recordgui" ? "SFXSeqAct_ShowCharacterRecordGUI" : "SFXSeqAct_ShowOptionsGUI";
        UClass* cls = eb.FindClass(opClass);
        TArray<UObject*>* objs = eb.GObjects();
        int found = 0, closed = 0;
        for (int i = 0; cls && objs && objs->Data && i < objs->Count; ++i) {
            UObject* o = objs->Data[i];
            if (!o || !eb.IsA(o, cls) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
            const bool active = (Field<uint32_t>(o, SeqOp_Flags) & 0x1u) != 0;
            ++found;
            std::string line = "Probe: " + cmd + ": " + eb.FullPath(o, 8) + (active ? " (running)" : " (not running)");
            if (active && arg == "continue") {
                const bool ok = eb.Call(o, "onScreenClosed", opClass, nullptr);
                if (ok) ++closed;
                line += ok ? ": onScreenClosed called (its Continue)" : ": onScreenClosed FAILED";
            }
            Log(line);
        }
        Log("Probe: " + cmd + " " + arg + ": " + std::to_string(found) + " op(s), " + std::to_string(closed) + " closed" + (cls ? "" : " (class not loaded)"));
    }
    else if (cmd == "galaxy") Galaxy(arg);         // v0.19.149 (the galaxy map for every player, research)
    else if (cmd == "cover") { const size_t sp = arg.find(' '); CoverLE2::Probe(arg, sp == std::string::npos ? nullptr : FindPawn(arg.substr(sp + 1, arg.find(' ', sp + 1) == std::string::npos ? std::string::npos : arg.find(' ', sp + 1) - sp - 1))); }   // v0.19.175 (the user dd130618: other players' cover)
    else if (cmd == "storm") PortGame::StormProbe(arg);   // v0.21.329: `<ms>`, with the forward key held
    else if (cmd == "meleetry") PortGame::MeleeTryProbe(arg);   // v0.21.334: `add | cast [fake] | status`
    else if (cmd == "melee") PortGame::MeleeProbe();      // v0.21.329
    else if (cmd == "flyhost") PortGame::FlyHostProbe(arg);   // v0.21.328: `on | off`
    else if (cmd == "aifire") PortGame::AiFireProbe(arg);   // v0.21.327: `skip | run`
    else if (cmd == "turnview") PortGame::TurnViewProbe(arg);      // v0.21.326: `<degrees> [ms]`, the view only
    else if (cmd == "playedlock") PortGame::PlayedLockProbe(arg);   // v0.21.326: `on | off`
    else if (cmd == "turnwatch") PortGame::TurnWatchProbe(arg);   // v0.21.325: `on | off | status`
    else if (cmd == "jokerwatch") JokerWatchLE2::Probe(arg);   // v0.21.285 (client): `on | off | status`
    else if (cmd == "selfdie") ClientDeathLE2::ProbeSelfDie(arg);   // v0.19.164 (the user 48da736d: a client's own death, the get-up test)
    else if (cmd == "heavy") Heavy(arg);           // v0.19.138 (heavy weapons for co-op players, research)
    else if (cmd == "pets") PetWatch(arg);         // v0.19.116 (O6 power pets, research)
    else if (cmd == "native") Native(arg);         // v0.19.122 (O1/O2 research: native code)
    else if (cmd == "fielddiff") FieldDiff(arg);   // v0.19.101 (P100-1)
    else if (cmd == "outfitlive") OutfitLive(arg);   // v0.19.106 (outfits at once)
    else if (cmd == "puppetmode") {   // v0.19.100 (P99-1): how ApplyPuppetTransform moves puppets; see EngineBridgeGame.cpp
        if (!arg.empty()) EngineBridge::Get().SetPuppetMode(std::atoi(arg.c_str()));
        const int m = EngineBridge::Get().PuppetMode();
        Log("Probe: puppetmode " + std::to_string(m) + ": " + ((m & 1) ? "walking at each move; " : "") + ((m & 2) ? "no acceleration; " : "") +
            ((m & 4) ? "acceleration toward the move at 1500; " : "") + ((m & 8) ? "PHYS_None while moving; " : "") + ((m & 16) ? "the old v0.19.101 way; " : "") + ((m & 32) ? "its controller moves it (MoveTowardLocation); " : "") + ((m & 64) ? "its controller moves it with its AI on while moving; " : "") +
            (m == 0 ? "the default (as a walking pawn)" : "") + " (1 walking, 2 no accel, 4 accel 1500, 8 PHYS_None while moving, 16 old way, 32 the controller moves it, 64 the same with its AI on)");
    }
    else if (cmd == "sethp" || cmd == "setsh") SetPool(arg, cmd == "setsh");
    else if (cmd == "min1") Min1(arg);
    else if (cmd == "invulnerable") Invulnerable(arg);
    else if (cmd == "joinsquad") {   // v0.21.334: `joinsquad <tag>`: this copy's pawn into this copy's squad (BioBaseSquad.AddMember)
        APawn* p = arg.empty() ? nullptr : FindPawn(arg);
        const int idx = p ? PortGame::RejoinSquad(p) : -1;
        std::string who;
        for (APawn* m : PortGame::SquadMembers()) who += (who.empty() ? "" : ", ") + EngineBridge::Get().NameWithNumber(m);
        Log("Probe: joinsquad " + arg + ": " + (p ? EngineBridge::Get().NameWithNumber(p) + " AddMember -> " + std::to_string(idx) : std::string("no pawn with that tag here")) + "; the squad now: " + who);
    }
    else if (cmd == "fragile") Fragile(arg);   // v0.21.224
    else if (cmd == "state") PawnState(arg);
    else if (cmd == "revive") Revive(arg);
    else if (cmd == "medigel") MedigelLE2::Probe(arg);   // v0.21.83
    else if (cmd == "hudweapon") HudWatchLE2::Probe();   // v0.21.84
    else if (cmd == "possess") Possess(arg);
    else if (cmd == "handback") HandBack();
    else if (cmd == "henchrecords") HenchRecords();
    else if (cmd == "door") Door(arg);
    else if (cmd == "skillgame") SkillGame(arg);   // v0.21.186
    else if (cmd == "followforced") {   // v0.21.264 (F4273-1): 0 = a spawner we started for the host may run by itself again, as before
        if (!arg.empty()) g_followForcedSpawners = std::atoi(arg.c_str()) != 0;
        Log(std::string("Probe: followforced ") + (g_followForcedSpawners ? "1 (a spawner we had to start follows the host's runs)" : "0 (as up to v0.21.263)"));
    }
    else if (cmd == "focusmute") {   // v0.21.268 (F4284-1): 1 = the game mutes itself without the focus, as up to v0.21.267
        if (!arg.empty()) FocusSound::SetGameMutes(std::atoi(arg.c_str()) != 0);
        Log("Probe: focusmute " + FocusSound::Describe());
    }
    else if (cmd == "lendguard") {   // v0.21.274 (F4382-1), host
        if (!arg.empty()) g_lendGuard = std::atoi(arg.c_str()) != 0;
        Log(std::string("Probe: lendguard ") + (g_lendGuard ? "1 (a lent squadmate takes no damage)" : "0 (a lent squadmate can be hurt, as up to v0.21.271)"));
    }
    else if (cmd == "ownscenecam") {   // v0.21.273 (F4378-1)
        if (!arg.empty()) g_sceneOwnCam = std::atoi(arg.c_str()) != 0;
        Log(std::string("Probe: ownscenecam ") + (g_sceneOwnCam ? "1 (a cutscene not level with the host's keeps its own camera)" : "0 (as up to v0.21.272)"));
    }
    else if (cmd == "slowload") SlowLoadArm(arg);   // v0.21.272: slowload <seconds 1-20> | off
    else if (cmd == "scenepace") {   // v0.21.270 (S1)
        if (!arg.empty()) g_scenePace = std::atoi(arg.c_str()) != 0;
        Log(std::string("Probe: scenepace ") + (g_scenePace ? "1 (a cutscene behind the host's plays 1.3 times faster until it is level)" : "0 (as up to v0.21.269)"));
    }
    else if (cmd == "joinspawn") {   // v0.21.269 (F4308-1)
        if (!arg.empty()) g_joinSpawn = std::atoi(arg.c_str()) != 0;
        Log(std::string("Probe: joinspawn ") + (g_joinSpawn ? "1 (the spawners of host enemies missing here for 10 s are started here)" : "0 (as up to v0.21.268)"));
    }
    else if (cmd == "holdspawners") {   // v0.21.267 (F4284-1)
        if (!arg.empty()) g_holdEnemySpawners = std::atoi(arg.c_str()) != 0;
        Log(std::string("Probe: holdspawners ") + (g_holdEnemySpawners ? "1 (a client's enemy spawners run for the host's runs only)" : "0 (as up to v0.21.266)"));
    }
    else if (cmd == "touchrun") {   // v0.21.262: 0 = a replayed touch only tests, as before
        if (!arg.empty()) PortGame::g_le2TouchRun = std::atoi(arg.c_str()) != 0;
        Log(std::string("Probe: touchrun ") + (PortGame::g_le2TouchRun ? "1 (the host's touch events run here)" : "0 (they only test, as up to v0.21.261)"));
    }
    else if (cmd == "kismetwatch") {
        m_kismetWatch = Lower(arg) != "off";
        m_usedEvents.clear();
        m_kismetEpoch = eb.WorldEpoch();
        if (m_kismetWatch) KismetScan();
        m_kismetScanAtMs = EngineBridge::NowMs() + 5000.0;
        Log(std::string("Probe: kismetwatch ") + (m_kismetWatch ? "on" : "off"));
    }
    else if (cmd == "quit") {
        Log("Probe: quit: console command 'exit'");
        eb.ExecuteConsoleCommand(L"exit");
    }
    else Log("Probe (ME2): unknown command '" + cmd + "' (try help)");
}

// v0.19.96 (REVIEW O2, 3 Nov A2/C7: idles and sits kept on the controlled squadmate, Legion sliding, the host's copy running in
// place): ME1's animwatch (v0.20.43/v0.20.47) for ME2. Every 0.5 s: where the pawn is, how fast it really moves, its velocity
// and physics, and the anim sequences that carry weight with the active child of each blend list (no child-weight prune: an
// additive node's base input reads weight 0 while it is the whole pose, ME1 000706).
// v0.19.114 (the user's 6 Nov decision: "For driving sequences, attempt to allow a secondary player to operate as the gunner").
// SFXGame: SFXVehicleHover is an SVehicle with one Driver; its weapon (Loadout, attached at Turret_Muzzle_1) aims by
// GetViewRotation = the driver controller's rotation, so the gun and the driver's camera share one aim. Before building a gunner,
// this logs what each copy has during a Hammerhead section.
// v0.19.138 (the user, 10 Nov: heavy weapons for co-op players; research). ME2 dump SFXGame.txt: BioPawn.CreateWeapon -> ReplaceWeapon
// (the group from SFXPlayerSquadLoadoutData.GetWeaponCategory, HeavyWeapons = 5; a new group is added while the pawn holds fewer than
// MaxWeapons); SetWeaponImmediately(class) equips the best weapon of that class; AddWeaponAnimSets takes the body's
// WeaponAnimSpecs[AnimType] (the human squadmates' BioH_*_00 bodies carry HMM_WG_* sets for types 4-8, Grunt's and Legion's none);
// SFXHeavyWeapon.ConsumeAmmo spends ammo only for a human-controlled Instigator; SFXTreasureUseModule.GiveAmmo refills the local
// PlayerController's pawn. heavy [list] | give [class] | equip | back | refill: on the pawn our PlayerController plays.
void Stage1Probe::Heavy(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    std::istringstream in(args);
    std::string verb, cls;
    in >> verb >> cls;
    verb = Lower(verb);
    UObject* pc = eb.PC();
    APawn* pawn = pc ? Field<APawn*>(pc, Controller_Pawn) : nullptr;
    if (!pawn || !eb.IsLiveObject(pawn)) { Log("Probe: heavy: no pawn under our PlayerController"); return; }
    auto nm = [&](const UObject* o) { return o && eb.IsLiveObject(o) ? eb.NameWithNumber(o) + " (" + eb.Name(eb.ClassOf(o)) + ")" : std::string("none"); };
    auto heavies = [&](std::vector<UObject*>& out) {
        out.clear();
        UObject* inv = Field<UObject*>(pawn, Pawn_InvManager);
        UObject* it = inv && eb.IsLiveObject(inv) ? Field<UObject*>(inv, InvManager_InventoryChain) : nullptr;
        for (int i = 0; it && eb.IsLiveObject(it) && i < 32; ++i, it = Field<UObject*>(it, Inventory_Next))
            out.push_back(it);
    };
    auto list = [&](const char* why) {
        std::vector<UObject*> items;
        heavies(items);
        UObject* cur = Field<UObject*>(pawn, Pawn_Weapon);
        std::string line = std::string("Probe: heavy: ") + why + ": " + nm(pawn) + " holds " + nm(cur) + "; inventory:";
        for (UObject* w : items) {
            line += " " + nm(w);
            if (eb.IsA(w, "SFXWeapon"))
                line += " [anim " + std::to_string(Field<uint8_t>(w, SFXWeapon_AnimType)) + (eb.IsA(w, "SFXHeavyWeapon")
                        ? ", heavy, ammo " + std::to_string(static_cast<int>(Field<float>(w, SFXWeapon_MagSizeValue) - Field<float>(w, SFXWeapon_AmmoUsedCount))) +
                          "/" + std::to_string(static_cast<int>(Field<float>(w, SFXWeapon_MagSizeValue)))
                        : std::string()) + "]";
        }
        if (items.empty()) line += " none";
        Log(line);
    };
    if (verb.empty() || verb == "list") { list("now"); return; }
    if (verb == "give") {
        UClass* c = nullptr;
        if (!cls.empty()) c = eb.FindClass(cls.c_str());
        else c = HeavyLE2::PartyHeavyClass();   // v0.19.139 (001033: a client loads the Vorcha's flamethrower first)
        if (!c && cls.empty()) if (TArray<UObject*>* objs = eb.GObjects()) {   // the first loaded heavy weapon class (any live SFXHeavyWeapon object's)
            for (int i = 0; i < objs->Count && !c; ++i) {
                UObject* o = objs->Data[i];
                if (!o || !eb.IsA(o, "SFXHeavyWeapon")) continue;
                UClass* oc = eb.ClassOf(o);
                if (oc && std::string(eb.Name(oc)) != "SFXHeavyWeapon") c = oc;
            }
        }
        if (!c) { Log("Probe: heavy: give: no " + (cls.empty() ? std::string("heavy weapon class loaded here") : "class " + cls + " loaded here")); return; }
        Parms::BioPawnCreateWeapon p{};
        p.WeaponClass = c;
        p.bEquipWeapon = 0;
        const bool ok = eb.Call(pawn, "CreateWeapon", "BioPawn", &p);
        Log("Probe: heavy: give " + std::string(eb.Name(c)) + " to " + nm(pawn) + ": CreateWeapon " + (ok ? "called" : "FAILED"));
        list("after give");
        return;
    }
    if (verb == "equip" || verb == "back") {
        UClass* c = nullptr;
        if (verb == "equip") {
            if (UObject* cur = Field<UObject*>(pawn, Pawn_Weapon); cur && eb.IsLiveObject(cur) && !eb.IsA(cur, "SFXHeavyWeapon")) m_heavyPrev = eb.ClassOf(cur);
            c = eb.FindClass("SFXHeavyWeapon");
        } else {
            c = m_heavyPrev && eb.IsLiveObject(m_heavyPrev) ? m_heavyPrev : nullptr;   // none (001033: nothing held before): put it away
        }
        if (!c && verb == "equip") { Log("Probe: heavy: equip: class SFXHeavyWeapon not found"); return; }
        Parms::SetWeaponImmediately s{};
        s.cWeapon = c;
        const bool ok = eb.Call(pawn, "SetWeaponImmediately", "BioPawn", &s);
        Log("Probe: heavy: " + verb + " (" + (c ? std::string(eb.Name(c)) : std::string("nothing noted: put away")) + ") on " + nm(pawn) + ": " + (ok ? (s.ReturnValue ? "OK" : "said no (none of that class)") : std::string("FAILED")));
        list(verb == "equip" ? "after equip" : "after back");
        return;
    }
    if (verb == "watch") {   // v0.19.141
        const double secs = cls.empty() ? 15.0 : std::atof(cls.c_str());
        m_heavyWatchUntilMs = EngineBridge::NowMs() + std::max(1.0, std::min(secs > 0 ? secs : 15.0, 120.0)) * 1000.0;
        m_heavyWatchNextMs = 0;
        m_heavySeen.clear();
        m_heavyStates.clear();
        Log("Probe: heavy watch: projectiles and heavy weapons for " + std::to_string(static_cast<int>(std::min(secs > 0 ? secs : 15.0, 120.0))) + " s");
        return;
    }
    if (verb == "refill") {
        std::vector<UObject*> items;
        heavies(items);
        int n = 0;
        for (UObject* w : items) if (eb.IsA(w, "SFXHeavyWeapon")) { Field<float>(w, SFXWeapon_AmmoUsedCount) = 0.0f; ++n; }
        Log("Probe: heavy: refill: " + std::to_string(n) + " heavy weapon(s) full");
        list("after refill");
        return;
    }
    // v0.19.145 (items 1 and 3): options = the unlocked heavy weapons (the Gear tab's group 5), numbered; choose <n|path> = the Gear tab's
    // pick (a client asks the host, as the menu's Equip; the host picks for its own pawn); plotgive <n|path> = what SFXSeqAct_GivePlotWeapon
    // does on this screen for Shepard (SFXEngine.PlayerLoadoutWeapons[5] and CreateWeapon on every SFXPawn_Player here)
    if (verb == "options" || verb == "choose" || verb == "plotgive") {
        std::vector<std::string> paths;
        HeavyLE2::HeavyOptions(pawn, paths);
        if (paths.empty()) {   // a body with no heavy animations has no options: plotgive still lists them
            APawn* any = nullptr;
            for (APawn* p : eb.CollectPawns()) if (HeavyLE2::BodyTakesHeavy(p) && eb.IsA(p, "SFXPawn_Player")) { any = p; break; }
            if (any) HeavyLE2::HeavyOptions(any, paths);
        }
        if (verb == "options") {
            std::string line = "Probe: heavy options for " + nm(pawn) + " (current " + HeavyLE2::CurrentHeavyPath(pawn) + "):";
            for (size_t i = 0; i < paths.size(); ++i) line += " " + std::to_string(i + 1) + "=" + paths[i];
            Log(paths.empty() ? line + " none unlocked (or no plot table)" : line);
            return;
        }
        std::string path = cls;
        const int n = std::atoi(cls.c_str());
        if (n >= 1 && static_cast<size_t>(n) <= paths.size()) path = paths[static_cast<size_t>(n) - 1];
        if (path.empty()) { Log("Probe: heavy: " + verb + ": give a number from heavy options or a path"); return; }
        if (verb == "choose") {
            if (NetManager::Get().IsClient()) {
                PortRanks::Get().RequestGear(5, path);
                Log("Probe: heavy: choose: asked the host for " + path + " in group 5 (the Gear tab's Equip)");
            } else {
                const std::string why = HeavyLE2::ChooseHeavy(pawn, path);
                Log("Probe: heavy: choose " + path + " for " + nm(pawn) + ": " + (why.empty() ? std::string("done") : why));
            }
            return;
        }
        UObject* engine = eb.SfxEngine();
        FNameRaw name{};
        UClass* c = HeavyLE2::LoadHeavyClass(path);
        if (!engine || !eb.FindName(path.c_str(), name) || !c) { Log("Probe: heavy: plotgive: " + path + " isn't a loaded class or name here"); return; }
        *reinterpret_cast<FNameRaw*>(reinterpret_cast<uint8_t*>(engine) + SFXEngine_PlayerLoadoutWeapons + 5 * sizeof(FNameRaw)) = name;
        std::string done;
        for (APawn* p : eb.CollectPawns()) {
            if (!eb.IsA(p, "SFXPawn_Player")) continue;
            Parms::BioPawnCreateWeapon cw{};
            cw.WeaponClass = c;
            cw.bEquipWeapon = 0;
            done += " " + eb.NameWithNumber(p) + (eb.Call(p, "CreateWeapon", "BioPawn", &cw) ? " OK" : " FAILED");
        }
        Log("Probe: heavy: plotgive " + path + ": PlayerLoadoutWeapons[5] written; CreateWeapon on" + (done.empty() ? std::string(" no Shepard here") : done));
        return;
    }
    Log("Probe: heavy: usage: heavy [list] | give [class] | equip | back | refill | watch [s] | options | choose <n|path> | plotgive <n|path>");
}

// v0.19.141 (QA 001047: on the host three enemies died together ~6 s after a client's Blackstorm shot, with no replay): heavy watch
// [s]: every 250 ms each new live Projectile (class, instigator, owner, place) and each heavy weapon whose state changes (its owner,
// state, ammo), for s seconds (default 15).
void Stage1Probe::HeavyWatchTick(double now) {
    if (now >= m_heavyWatchUntilMs) { Log("Probe: heavy watch: done (" + std::to_string(m_heavySeen.size()) + " projectiles seen)"); m_heavyWatchUntilMs = 0; return; }
    if (now < m_heavyWatchNextMs) return;
    m_heavyWatchNextMs = now + 250.0;
    EngineBridge& eb = EngineBridge::Get();
    TArray<UObject*>* objs = eb.GObjects();
    if (!objs) return;
    auto nm = [&](UObject* o) { return o && eb.IsLiveObject(o) ? eb.NameWithNumber(o) + " (" + eb.Name(eb.ClassOf(o)) + ")" : std::string("none"); };
    for (int i = 0; i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o) continue;
        const bool proj = eb.IsA(o, "Projectile"), heavy = !proj && eb.IsA(o, "SFXHeavyWeapon");
        if (!proj && !heavy) continue;
        if (eb.NameWithNumber(o).rfind("Default__", 0) == 0 || eb.IsPendingKill(o)) continue;
        if (proj) {
            if (!m_heavySeen.insert(o).second) continue;
            const FVector at = eb.Location(static_cast<AActor*>(o));
            char pos[80];
            snprintf(pos, sizeof(pos), " at (%.0f, %.0f, %.0f)", at.X, at.Y, at.Z);
            Log("Probe: heavy watch: projectile " + nm(o) + ", instigator " + nm(Field<UObject*>(o, Actor_InstigatorField)) + ", owner " +
                nm(Field<UObject*>(o, Actor_OwnerField)) + pos);
        } else {
            const std::string st = StateOf(o) + " ammo used " + std::to_string(static_cast<int>(Field<float>(o, SFXWeapon_AmmoUsedCount)));
            auto it = m_heavyStates.find(o);
            if (it != m_heavyStates.end() && it->second == st) continue;
            m_heavyStates[o] = st;
            Log("Probe: heavy watch: " + nm(o) + " of " + nm(Field<UObject*>(o, Actor_OwnerField)) + ": state " + st);
        }
    }
}

void Stage1Probe::HammerWatch(const std::string& args) {
    std::istringstream in(args);
    std::string what;
    in >> what;
    if (Lower(what) == "off") { if (m_hammerUntilMs > 0) Log("Probe: hammer: off"); m_hammerUntilMs = 0; return; }
    if (Lower(what) == "hurt" || Lower(what) == "kill") { HammerLE2::HostProbe(Lower(args)); return; }   // v0.19.180
    if (Lower(what) == "nodes") { HammerLE2::ListNodes(); return; }   // v0.21.5
    if (Lower(what) == "target") { HammerLE2::TargetProbe(Lower(args)); return; }   // v0.21.102 (002722)
    if (Lower(what) == "split") { HammerLE2::SplitProbe(Lower(args)); return; }   // v0.21.108 (A4 split fire)
    if (Lower(what) == "goto") { std::string rest; std::getline(in, rest); HammerLE2::GotoForTest(rest); return; }   // v0.21.5
    if (Lower(what) == "chase") { double s = 1.0; in >> s; HammerLE2::ChaseForTest(s); return; }   // v0.21.202 (me2-qa, the car chase)
    if (Lower(what) == "mine") { double s = 6.0; in >> s; HammerLE2::MineForTest(s); return; }   // v0.21.3 (me2-qa, H212-4)
    if (Lower(what) == "spawn" || Lower(what) == "drive" || Lower(what) == "leave" || Lower(what) == "remove" || Lower(what) == "killown") {   // v0.19.147 (killown v0.19.162, QA 001223)
        HammerSpawn(args);
        return;
    }
    const double secs = what.empty() ? 20.0 : std::atof(what.c_str());
    const double now = EngineBridge::NowMs();
    m_hammerUntilMs = now + std::max(1.0, std::min(secs > 0 ? secs : 20.0, 300.0)) * 1000.0;
    m_hammerNextMs = now;
    Log("Probe: hammer: watching the vehicles for " + std::to_string(static_cast<int>((m_hammerUntilMs - now) / 1000.0)) + " s");
}

void Stage1Probe::HammerWatchTick(double now) {
    if (now >= m_hammerUntilMs) { Log("Probe: hammer: done"); m_hammerUntilMs = 0; return; }
    if (now < m_hammerNextMs) return;
    m_hammerNextMs = now + 1000.0;
    EngineBridge& eb = EngineBridge::Get();
    auto nm = [&](UObject* o) { return o && eb.IsLiveObject(o) ? eb.NameWithNumber(o) + " (" + eb.Name(eb.ClassOf(o)) + ")" : std::string("none"); };
    UObject* pc = eb.PC();
    UObject* myPawn = pc ? Field<UObject*>(pc, Controller_Pawn) : nullptr;
    UObject* view = pc ? Field<UObject*>(pc, PC_ViewTarget) : nullptr;
    std::string line = "Probe: hammer: mode " + std::to_string(eb.CurrentGameMode()) + ", our pawn " + nm(myPawn) + ", view target " + nm(view);
    int n = 0;
    // v0.19.159 (QA 001217: the watch listed only the level's Hammerhead, not the one we drove): the pawn list, plus our spawned
    // vehicles and our own pawn when it's a vehicle; with its velocity
    std::vector<APawn*> list;
    for (APawn* v : eb.CollectPawns()) if (eb.IsA(v, "Vehicle")) list.push_back(v);
    std::vector<UObject*> extra(m_hammerSpawned.begin(), m_hammerSpawned.end());
    extra.push_back(myPawn);
    for (UObject* o : extra)
        if (o && eb.IsLiveObject(o) && !eb.IsPendingKill(o) && eb.IsA(o, "Vehicle") &&
            std::find(list.begin(), list.end(), static_cast<APawn*>(o)) == list.end()) list.push_back(static_cast<APawn*>(o));
    for (APawn* v : list) {
        ++n;
        UObject* drv = Field<UObject*>(v, Vehicle_Driver);
        UObject* ctl = eb.ControllerOf(v);
        UObject* wpn = Field<UObject*>(v, Pawn_Weapon);
        const FVector l = eb.Location(v);
        const FRotator r = Field<FRotator>(v, Actor_Rotation);
        char buf[256];
        std::snprintf(buf, sizeof(buf), " at (%.0f %.0f %.0f) yaw %d pitch %d, physics %d%s", l.X, l.Y, l.Z, r.Yaw & 0xFFFF, r.Pitch & 0xFFFF,
                      Field<uint8_t>(v, Actor_Physics), (Field<uint32_t>(v, Actor_HiddenFlags) & Actor_bHidden) ? ", hidden" : "");
        line += "; vehicle " + nm(v) + buf + ", driver " + nm(drv) + ", controller " + nm(ctl);
        const FVector vel = Field<FVector>(v, Actor_Velocity);
        std::snprintf(buf, sizeof(buf), ", speed %.0f", std::sqrt(vel.X * vel.X + vel.Y * vel.Y + vel.Z * vel.Z));
        line += buf;
        if (ctl && eb.IsLiveObject(ctl)) {
            const FRotator cr = Field<FRotator>(ctl, Actor_Rotation);
            std::snprintf(buf, sizeof(buf), " (aim yaw %d pitch %d)", cr.Yaw & 0xFFFF, cr.Pitch & 0xFFFF);
            line += buf;
        }
        line += ", weapon " + nm(wpn);
    }
    if (!n) line += "; no vehicle in the pawn list";
    Log(line);
}

// v0.19.147 (the user 11 Nov ~16:25, idea 2, research): a Hammerhead for each player. The Firewalker levels make theirs with Kismet:
// BioD_N7Shipwreck Main_Sequence.Hammerhead_Container.SeqAct_ActorFactory_0 ("Spawn a new vehicle at the desired location"), whose
// ActorFactoryArchetype_1 names BioChar_HammerHeadDLC.Hammerhead.HammerHeadArchetype (SFXVehicleHover_Content_DLC_00_Shared), then
// SeqAct_Possess_0 ("player gains control of the hammerhead"), which Controller.OnPossess turns into Vehicle.TryToDrive(Pawn)
// (Engine.txt #6552). `hammer spawn [side]` does what the factory does: Actor.Spawn(the live vehicle's class, template = its
// ObjectArchetype), `side` units to its right (default 700). ME2 has crashed in Actor.Spawn with a mech archetype (+0x58486b): this
// is the test of whether a vehicle archetype is safe.
//   hammer drive [n]   our pawn TryToDrive the n-th vehicle (default: the newest we spawned); hammer leave: DriverLeave(true)
//   hammer remove      destroys the vehicles we spawned (leave first)
// v0.19.160 (QA 001219): the vehicles `hammer spawn` made here are ours: PortSquad's mirror of the host's Shepard skips them
// (v0.19.161: HammerLE2 holds the list with its own vehicle)
// v0.21.119 (the user, 15 Dec ~08:00: "See if you can work out the issue with adding bodies, but if it's unsolvable, A."): can ME2
// spawn a second Shepard body (for a client playing its own Shepard where the host has no squad, as on Arrival)? The two earlier
// crashes were both in the engine's native spawn (0x5845e0): `cooptest spawncopy` of a YMIR mech, 000108/000109, at +0x58486b, called
// on our player pawn with no owner; `hammer spawn`, 001211, at +0x5848ba, called on the host's PC. The second was read from the dump:
// the native spawn puts the actor in its OWNER's Outer as a level (+0x60 Actors, +0x2A4 a second list), the owner being SpawnOwner
// else the caller, and the host PC's Outer gave garbage there. Spawning on the level's own Hammerhead fixed it, and ME2 spawns
// Hammerheads, inventory managers and AI controllers since. So the body is spawned on an actor whose Outer is checked to be a Level:
// `world` = the WorldInfo (its Outer is the persistent level), the default; `pawn` = our player pawn (000108's way, to confirm the
// cause; refused unless its Outer is a Level, or with `force`). Template: `arch` = our Shepard's ObjectArchetype (never a live actor),
// `none` = the class only; pActorType = our Shepard's. The body gets no controller and can't be damaged; `follow` puts it where the
// host's Shepard is (the host's samples; with no session, 200 units ahead of us) each tick.
void Stage1Probe::ShepBody(const std::string& args) {
    std::istringstream in(args);
    std::string what, a1, a2, a3;
    in >> what >> a1 >> a2 >> a3;
    what = Lower(what);
    EngineBridge& eb = EngineBridge::Get();
    auto nm = [&](UObject* o) { return o && eb.IsLiveObject(o) ? eb.NameWithNumber(o) + " (" + eb.Name(eb.ClassOf(o)) + ")" : std::string("none"); };
    m_shepBodies.erase(std::remove_if(m_shepBodies.begin(), m_shepBodies.end(), [&](UObject* o) { return !o || !eb.IsLiveObject(o) || eb.IsPendingKill(o); }),
                       m_shepBodies.end());
    APawn* me = eb.PlayerPawn();
    auto describe = [&](UObject* b) {
        APawn* p = static_cast<APawn*>(b);
        const FVector l = eb.Location(p);
        UObject* outer = Field<UObject*>(b, Object_Outer);
        char buf[240];
        std::snprintf(buf, sizeof buf, " at (%.0f %.0f %.0f), physics %d, hidden %d, health %.0f/%.0f, outer ", l.X, l.Y, l.Z, Field<uint8_t>(b, Actor_Physics),
                      (Field<uint32_t>(b, Actor_HiddenFlags) & Actor_bHidden) ? 1 : 0, eb.GetHealth(p), eb.GetMaxHealth(p));
        return nm(b) + buf + nm(outer) + ", controller " + nm(eb.ControllerOf(p)) + ", weapon " + nm(Field<UObject*>(b, Pawn_Weapon)) +
               ", pawn type " + nm(PortGame::ActorTypeOf(p)) + ", archetype " + nm(Field<UObject*>(b, Object_ObjectArchetype)) +
               ", morph head " + nm(Field<UObject*>(b, BioPawn_MorphHead));   // v0.21.120
    };
    if (what == "info" || what.empty()) {
        Log("Probe: shepbody: " + std::to_string(m_shepBodies.size()) + " bodies; our pawn " + (me ? describe(me) : std::string("none")));
        for (UObject* b : m_shepBodies) Log("Probe: shepbody:   " + describe(b));
        return;
    }
    if (what == "remove") {
        for (UObject* b : m_shepBodies) { Parms::BoolReturn d{}; const bool ok = eb.Call(b, "Destroy", "Actor", &d); Log("Probe: shepbody: destroyed " + nm(b) + ": " + (ok ? "ok" : "FAILED")); }
        m_shepBodies.clear();
        m_shepUntilMs = 0;
        return;
    }
    if (what == "follow") {
        const double secs = a1.empty() ? 60.0 : std::atof(a1.c_str());
        if (a1 == "off" || secs <= 0) { m_shepUntilMs = 0; Log("Probe: shepbody: follow off"); return; }
        m_shepUntilMs = EngineBridge::NowMs() + std::min(secs, 600.0) * 1000.0;
        m_shepNextLogMs = 0;
        m_shepPuppet = Lower(a2) != "set";   // v0.21.120: the puppet mover (velocity, acceleration, walking) unless 'set' (.119's SetLocation)
        Log("Probe: shepbody: follow for " + std::to_string(static_cast<int>(std::min(secs, 600.0))) + " s (" + std::to_string(m_shepBodies.size()) + " bodies), " +
            (m_shepPuppet ? "by the puppet mover" : "by SetLocation only"));
        return;
    }
    // v0.21.120 (002984: the spawned body had the default face): the game's own two steps. SpawnDefaultPawnFor gives a new player pawn
    // its MorphHead (UpdateBodyAppearance falls back to the pawn type's m_oMorphFace when it is None); the outfit screen
    // (SFXSFHandler_Personalization.ApplyChanges) calls SFXPawn_Player.CopyPawnAppearance(the UI pawn) on the player pawn, which copies
    // the outfit IDs and calls UpdateAppearance. Here the body gets our MorphHead (shared, ours keeps it) and copies from our pawn.
    if (what == "look") {
        if (!me || !eb.IsLiveObject(me) || !eb.IsA(me, "SFXPawn_Player")) { Log("Probe: shepbody: our pawn " + nm(me) + " is no SFXPawn_Player"); return; }
        UObject* morph = Field<UObject*>(me, BioPawn_MorphHead);
        if (morph && !eb.IsLiveObject(morph)) morph = nullptr;
        if (m_shepBodies.empty()) Log("Probe: shepbody: no bodies to dress");
        for (UObject* b : m_shepBodies) {
            if (!eb.IsA(b, "SFXPawn_Player")) { Log("Probe: shepbody: " + nm(b) + " is no SFXPawn_Player"); continue; }
            UObject* before = Field<UObject*>(b, BioPawn_MorphHead);
            if (morph && Lower(a1) != "nohead") Field<UObject*>(b, BioPawn_MorphHead) = morph;
            Parms::CopyPawnAppearance cp{ me };
            const bool ok = eb.Call(b, "CopyPawnAppearance", "SFXPawn_Player", &cp);
            Log("Probe: shepbody: look: " + nm(b) + " morph head " + nm(before) + " -> " + nm(Field<UObject*>(b, BioPawn_MorphHead)) + " (ours " + nm(morph) +
                "), CopyPawnAppearance(" + nm(me) + "): " + (ok ? "ok" : "FAILED"));
            // v0.21.121 (002994: our Shepard wore its breather helmet on the N7 wreck, the body a bare head): CopyPawnAppearance copies HelmetID
            // but not OverrideHelmetID (ForceShowHelmet's, used first by UpdateBodyAppearance) nor bUseCasualAppearance; copy both, update again
            const int32_t ovr = Field<int32_t>(me, PlayerPawn_OverrideHelmetID), ovrWas = Field<int32_t>(b, PlayerPawn_OverrideHelmetID);
            const bool casual = (Field<uint32_t>(me, PlayerPawn_FlagsDB0) & PlayerPawn_bUseCasualAppearance) != 0;
            const bool casualWas = (Field<uint32_t>(b, PlayerPawn_FlagsDB0) & PlayerPawn_bUseCasualAppearance) != 0;
            if (Lower(a1) != "nohelmet") {
                Field<int32_t>(b, PlayerPawn_OverrideHelmetID) = ovr;
                uint32_t& f = Field<uint32_t>(b, PlayerPawn_FlagsDB0);
                f = casual ? (f | PlayerPawn_bUseCasualAppearance) : (f & ~PlayerPawn_bUseCasualAppearance);
                const bool up = eb.Call(b, "UpdateAppearance", "SFXPawn_Player", nullptr);
                Log("Probe: shepbody: look: helmet " + std::to_string(Field<int32_t>(me, PlayerPawn_HelmetID)) + " (ours) / " +
                    std::to_string(Field<int32_t>(b, PlayerPawn_HelmetID)) + " (body), override " + std::to_string(ovrWas) + " -> " + std::to_string(ovr) +
                    ", casual " + (casualWas ? "1" : "0") + " -> " + (casual ? "1" : "0") + ", UpdateAppearance: " + (up ? "ok" : "FAILED"));
            }
            Log("Probe: shepbody:   " + describe(b));
        }
        return;
    }
    // v0.21.121 (002994: the body followed our yaw, so every still showed its back): 'turn <deg>' adds a yaw to what the bodies follow
    // and turns them now (180 = they face the way we came, toward a camera behind them)
    if (what == "turn") {
        const double deg = a1.empty() ? 180.0 : std::atof(a1.c_str());
        m_shepYawOff = static_cast<int32_t>(deg * 65536.0 / 360.0);
        for (UObject* b : m_shepBodies) {
            const FRotator r = Field<FRotator>(b, Actor_Rotation);
            Parms::SetRotation rot{ { 0, r.Yaw + m_shepYawOff, 0 }, 0 };
            eb.Call(b, "SetRotation", "Actor", &rot);
            if (eb.IsA(b, "Pawn")) Field<FRotator>(b, Pawn_DesiredRotation) = FRotator(0, r.Yaw + m_shepYawOff, 0);
        }
        Log("Probe: shepbody: turn " + std::to_string(static_cast<int>(deg)) + " degrees (yaw offset " + std::to_string(m_shepYawOff) + ") on " +
            std::to_string(m_shepBodies.size()) + " bodies");
        return;
    }
    if (what != "spawn") { Log("Probe: shepbody: spawn [world|pawn] [arch|none] [force] | look [nohead|nohelmet] | turn [deg] | follow [s|off] [set] | info | remove"); return; }
    if (!me || !eb.IsLiveObject(me) || !eb.IsA(me, "SFXPawn_Player")) { Log("Probe: shepbody: our pawn " + nm(me) + " is no SFXPawn_Player (play Shepard first)"); return; }
    if (m_shepBodies.size() >= 3) { Log("Probe: shepbody: 3 bodies already; remove first"); return; }
    const std::string ownerWay = Lower(a1).empty() ? "world" : Lower(a1);
    const std::string tmplWay = (Lower(a2).empty() || Lower(a2) == "force") ? "arch" : Lower(a2);
    const bool force = Lower(a2) == "force" || Lower(a3) == "force";
    UObject* pcOuter = eb.PC() ? Field<UObject*>(eb.PC(), Object_Outer) : nullptr;
    UObject* meOuter = Field<UObject*>(me, Object_Outer);
    UObject* wi = eb.WorldInfo();
    UObject* wiOuter = wi ? Field<UObject*>(wi, Object_Outer) : nullptr;
    Log("Probe: shepbody: outers: our PC's " + nm(pcOuter) + ", our pawn's " + nm(meOuter) + ", the WorldInfo's " + nm(wiOuter));
    UObject* owner = ownerWay == "pawn" ? static_cast<UObject*>(me) : wi;
    UObject* ownerOuter = ownerWay == "pawn" ? meOuter : wiOuter;
    if (!owner || !eb.IsLiveObject(owner)) { Log("Probe: shepbody: no " + ownerWay + " to spawn on"); return; }
    if ((!ownerOuter || !eb.IsLiveObject(ownerOuter) || !eb.IsA(ownerOuter, "Level")) && !force) {
        Log("Probe: shepbody: " + nm(owner) + "'s outer " + nm(ownerOuter) + " is no Level: not spawning (the crash's way; add force to try it)");
        return;
    }
    UObject* arch = Field<UObject*>(me, Object_ObjectArchetype);
    UObject* type = PortGame::ActorTypeOf(me);
    if (tmplWay == "arch" && (!arch || !eb.IsLiveObject(arch) || arch == me)) { Log("Probe: shepbody: our pawn has no archetype to use"); return; }
    if (!type) { Log("Probe: shepbody: our pawn has no pawn type (a spawn without one crashed ME2, 000108)"); return; }
    const FVector l = eb.Location(me);
    const FRotator r = Field<FRotator>(me, Actor_Rotation);
    const double yaw = (r.Yaw & 0xFFFF) * (6.283185307179586 / 65536.0);
    Parms::ActorSpawn sp{};
    sp.SpawnClass = eb.ClassOf(me);
    sp.SpawnOwner = owner;
    sp.SpawnLocation = { l.X + static_cast<float>(std::cos(yaw) * 200.0), l.Y + static_cast<float>(std::sin(yaw) * 200.0), l.Z + 20.0f };
    sp.SpawnRotation = { 0, r.Yaw, 0 };
    sp.ActorTemplate = tmplWay == "arch" ? arch : nullptr;
    sp.pActorType = type;
    sp.bNoCollisionFail = 1;
    Log("Probe: shepbody: Actor.Spawn(" + std::string(eb.Name(eb.ClassOf(me))) + ", template " + (sp.ActorTemplate ? eb.FullPath(arch, 12) : std::string("none")) +
        ", pawn type " + nm(type) + ", on and owned by " + nm(owner) + ") 200 units ahead of us...");
    const bool called = eb.Call(owner, "Spawn", "Actor", &sp);
    UObject* b = static_cast<UObject*>(sp.ReturnValue);
    if (!b || !eb.IsLiveObject(b)) { Log("Probe: shepbody: " + std::string(called ? "called" : "the call FAILED") + ", returned none"); return; }
    m_shepBodies.push_back(b);
    Field<uint32_t>(b, Actor_Flags27C) &= ~Actor_bCanBeDamaged;
    Log("Probe: shepbody: spawned " + describe(b) + "; it can't be damaged");
}

void Stage1Probe::ShepBodyTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (now >= m_shepUntilMs) { m_shepUntilMs = 0; Log("Probe: shepbody: follow done"); return; }
    APawn* me = eb.PlayerPawn();
    TransformSample s{};
    const bool host = NetManager::Get().IsClient() && PortSquad::Get().RemoteSample(0, now, s);
    FVector at, vel(0, 0, 0);
    int32_t yaw = 0;
    if (host) { at = FVector(s.pos[0], s.pos[1], s.pos[2]); vel = FVector(s.vel[0], s.vel[1], s.vel[2]); yaw = s.yaw; }
    else if (me && eb.IsLiveObject(me)) {
        const FRotator r = Field<FRotator>(me, Actor_Rotation);
        const double y = (r.Yaw & 0xFFFF) * (6.283185307179586 / 65536.0);
        const FVector l = eb.Location(me);
        at = FVector(l.X + static_cast<float>(std::cos(y) * 200.0), l.Y + static_cast<float>(std::sin(y) * 200.0), l.Z);
        vel = Field<FVector>(me, Actor_Velocity);
        yaw = r.Yaw;
    } else return;
    yaw += m_shepYawOff;   // v0.21.121 ('turn')
    const bool logNow = now >= m_shepNextLogMs;
    if (logNow) m_shepNextLogMs = now + 2000.0;
    int k = 0;
    for (UObject* b : m_shepBodies) {
        if (!b || !eb.IsLiveObject(b) || eb.IsPendingKill(b)) continue;
        const FVector spot(at.X, at.Y + 120.0f * k++, at.Z);
        if (m_shepPuppet) eb.ApplyPuppetTransform(static_cast<APawn*>(b), spot, FRotator(0, yaw, 0), vel);   // v0.21.120: as the host's copies move
        else {
            Parms::SetLocation loc{ { spot.X, spot.Y, spot.Z }, 0 };
            eb.Call(b, "SetLocation", "Actor", &loc);
            Parms::SetRotation rot{ { 0, yaw, 0 }, 0 };
            eb.Call(b, "SetRotation", "Actor", &rot);
        }
        if (logNow) {
            const FVector l = eb.Location(static_cast<APawn*>(b));
            char buf[200];
            std::snprintf(buf, sizeof buf, ": at (%.0f %.0f %.0f), asked (%.0f %.0f %.0f) from %s, physics %d, speed asked %.0f, has %.0f", l.X, l.Y, l.Z, spot.X, spot.Y, spot.Z,
                          host ? "the host's samples" : "our pawn", Field<uint8_t>(b, Actor_Physics), vel.Size2D(), Field<FVector>(b, Actor_Velocity).Size2D());
            Log("Probe: shepbody: " + eb.NameWithNumber(b) + buf);
        }
    }
}

void Stage1Probe::HammerSpawn(const std::string& args) {
    std::istringstream in(args);
    std::string what;
    in >> what;
    what = Lower(what);
    EngineBridge& eb = EngineBridge::Get();
    auto nm = [&](UObject* o) { return o && eb.IsLiveObject(o) ? eb.NameWithNumber(o) + " (" + eb.Name(eb.ClassOf(o)) + ")" : std::string("none"); };
    std::vector<APawn*> vehicles;
    for (APawn* v : eb.CollectPawns()) if (eb.IsA(v, "SFXVehicleHover")) vehicles.push_back(v);
    m_hammerSpawned.erase(std::remove_if(m_hammerSpawned.begin(), m_hammerSpawned.end(),
                                         [&](UObject* o) { return !o || !eb.IsLiveObject(o) || eb.IsPendingKill(o) || !eb.IsA(o, "SFXVehicleHover"); }),
                          m_hammerSpawned.end());
    APawn* ours = eb.PlayerPawn();
    if (what == "spawn") {
        double side = 700.0;
        in >> side;
        APawn* src = nullptr;
        for (APawn* v : vehicles)
            if (std::find(m_hammerSpawned.begin(), m_hammerSpawned.end(), v) == m_hammerSpawned.end()) { src = v; break; }
        if (!src) { Log("Probe: hammer spawn: no Hammerhead of the level here (" + std::to_string(vehicles.size()) + " vehicles)"); return; }
        UObject* arch = Field<UObject*>(src, Object_ObjectArchetype);
        UClass* cls = eb.ClassOf(src);
        if (!arch || !eb.IsLiveObject(arch) || eb.FullPath(arch, 12).find("TheWorld") != std::string::npos) {
            Log("Probe: hammer spawn: " + nm(src) + "'s archetype " + nm(arch) + " is not an archetype; not spawning");
            return;
        }
        const FVector l = eb.Location(src);
        const FRotator r = Field<FRotator>(src, Actor_Rotation);
        const double yaw = (r.Yaw & 0xFFFF) * (6.283185307179586 / 65536.0);
        Parms::ActorSpawn sp{};
        sp.SpawnClass = cls;
        sp.SpawnLocation = { l.X - static_cast<float>(std::sin(yaw) * side), l.Y + static_cast<float>(std::cos(yaw) * side), l.Z + 120.0f };
        sp.SpawnRotation = { 0, r.Yaw, 0 };
        sp.ActorTemplate = arch;
        sp.bNoCollisionFail = 1;
        // v0.19.158 (QA 001211: the host crashed in the native spawn, MassEffect2.exe+0x5848ba): execSpawn's owner is SpawnOwner, else
        // the caller (the PC), and the native spawn puts the new actor in the OWNER's Outer as a level (+0x60 Actors, +0x2A4 a second
        // actor list). The host's read garbage there. So the owner is now the level's own Hammerhead (spawned by the level's factory,
        // so its Outer is a real level), checked to be a Level first; both Outers are logged.
        UObject* pcOuter = eb.PC() ? Field<UObject*>(eb.PC(), Object_Outer) : nullptr;
        UObject* srcOuter = Field<UObject*>(src, Object_Outer);
        Log("Probe: hammer spawn: the PC's outer " + nm(pcOuter) + ", " + nm(src) + "'s outer " + nm(srcOuter));
        if (!srcOuter || !eb.IsLiveObject(srcOuter) || !eb.IsA(srcOuter, "Level")) {
            Log("Probe: hammer spawn: " + nm(src) + "'s outer is no Level; not spawning");
            return;
        }
        sp.SpawnOwner = src;
        Log("Probe: hammer spawn: Actor.Spawn(" + std::string(eb.Name(cls)) + ", template " + eb.FullPath(arch, 12) + ", owner " + nm(src) + ") beside it...");
        const bool called = eb.Call(src, "Spawn", "Actor", &sp);
        UObject* v = static_cast<UObject*>(sp.ReturnValue);
        if (v) { m_hammerSpawned.push_back(v); HammerLE2::NoteProbeVehicle(v); }
        char buf[200];
        const FVector nl = v ? eb.Location(static_cast<APawn*>(v)) : FVector();
        std::snprintf(buf, sizeof(buf), " at (%.0f %.0f %.0f), physics %d", nl.X, nl.Y, nl.Z, v ? Field<uint8_t>(v, Actor_Physics) : 0);
        Log("Probe: hammer spawn: " + std::string(called ? "called" : "the call FAILED") + ", returned " + nm(v) + (v ? buf : "") +
            ", controller " + (v ? nm(eb.ControllerOf(static_cast<APawn*>(v))) : std::string("-")) +
            ", weapon " + (v ? nm(Field<UObject*>(v, Pawn_Weapon)) : std::string("-")));
        return;
    }
    if (what == "killown") { HammerLE2::KillOwnForTest(); return; }   // v0.19.161
    if (what == "drive") {
        int n = -1;
        in >> n;
        APawn* v = n >= 0 ? (n < static_cast<int>(vehicles.size()) ? vehicles[n] : nullptr)
                          : (m_hammerSpawned.empty() ? nullptr : static_cast<APawn*>(m_hammerSpawned.back()));
        if (!v || !ours) { Log("Probe: hammer drive: no such vehicle (" + std::to_string(vehicles.size()) + " here; 0-based) or no pawn of ours"); return; }
        Parms::TryToDrive p{};
        p.P = ours;
        const bool called = eb.Call(v, "TryToDrive", "Vehicle", &p);
        Log("Probe: hammer drive: " + nm(ours) + " TryToDrive " + nm(v) + ": " + (called ? (p.ReturnValue ? "true" : "false") : std::string("call FAILED")) +
            "; now our pawn " + nm(eb.PlayerPawn()) + ", its driver " + nm(Field<UObject*>(v, Vehicle_Driver)) + ", mode " + std::to_string(eb.CurrentGameMode()));
        return;
    }
    if (what == "leave") {
        if (!ours || !eb.IsA(ours, "Vehicle")) { Log("Probe: hammer leave: our pawn " + nm(ours) + " is no vehicle"); return; }
        Parms::DriverLeave p{};
        p.bForceLeave = 1;
        const bool called = eb.Call(ours, "DriverLeave", "Vehicle", &p);
        Log("Probe: hammer leave: DriverLeave(true) on " + nm(ours) + ": " + (called ? (p.ReturnValue ? "true" : "false") : std::string("call FAILED")) +
            "; now our pawn " + nm(eb.PlayerPawn()));
        return;
    }
    int removed = 0;   // remove
    for (UObject* v : m_hammerSpawned) {
        if (eb.PlayerPawn() == v) { Log("Probe: hammer remove: we drive " + nm(v) + "; `hammer leave` first"); continue; }
        Parms::BoolReturn d{};
        if (eb.Call(v, "Destroy", "Actor", &d)) ++removed;
    }
    Log("Probe: hammer remove: " + std::to_string(removed) + " of " + std::to_string(m_hammerSpawned.size()) + " destroyed");
    m_hammerSpawned.clear();
}

// v0.19.149 (the user 11 Nov ~18:45, probes first; docs/LE2/DESIGN_galaxy_map_and_hammerhead_2026-11-11.md). The dump (SFXGame.txt):
// a probe hit runs SFXGameModeOrbital.GiveResource -> SFXInventoryManager.AdjustResource on the local controller's pawn; LaunchProbe
// spends resource 8; BuyFuel / BuyProbes take credits. Resources: EInventoryResourceTypes (SDK LE2) 0 credits, 4 Element Zero,
// 5 Iridium, 6 Palladium, 7 Platinum, 8 probes, 9 fuel. A planet's minerals: BioPlanet.Features (SFXPlanetFeature Amount, ScaledAmount).
static UObject* GalaxyInventory() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    UObject* pawn = pc ? Field<UObject*>(pc, Controller_Pawn) : nullptr;
    UObject* inv = pawn && eb.IsLiveObject(pawn) ? Field<UObject*>(pawn, Pawn_InvManager) : nullptr;
    return inv && eb.IsLiveObject(inv) && eb.IsA(inv, "SFXInventoryManager") ? inv : nullptr;
}

static std::string GalaxyLine() {
    EngineBridge& eb = EngineBridge::Get();
    std::string line;
    UObject* inv = GalaxyInventory();
    if (!inv) line = "no inventory";
    else {
        static const int kRes[] = { 0, 4, 5, 6, 7, 8, 9 };
        static const char* kName[] = { "credits", "eezo", "iridium", "palladium", "platinum", "probes", "fuel" };
        for (int i = 0; i < 7; ++i) {
            Parms::GetResource p{};
            p.eInvResType = static_cast<uint8_t>(kRes[i]);
            const bool ok = eb.Call(inv, "GetResource", "SFXInventoryManager", &p);
            line += std::string(i ? ", " : "") + kName[i] + " " + (ok ? std::to_string(p.ReturnValue) : std::string("?"));
        }
    }
    UObject* gm = PortGame::GameModeObject(9);
    UObject* cam = (gm && eb.IsA(gm, "SFXGameModeGalaxy")) ? Field<UObject*>(gm, GameModeGalaxy_GalaxyCam) : nullptr;
    UObject* planet = (cam && eb.IsLiveObject(cam) && eb.IsA(cam, "BioCameraBehaviorGalaxy")) ? Field<UObject*>(cam, GalaxyCam_CurrentPlanet) : nullptr;
    if (planet && eb.IsLiveObject(planet) && eb.IsA(planet, "BioPlanet")) {
        line += "; planet " + eb.NameWithNumber(planet) + ":";
        auto& feats = Field<TArray<UObject*>>(planet, BioPlanet_Features);
        int shown = 0;
        for (int i = 0; feats.Data && i < feats.Count && i < 16; ++i) {
            UObject* f = feats.Data[i];
            if (!f || !eb.IsLiveObject(f)) continue;
            char buf[96];
            std::snprintf(buf, sizeof(buf), " [type %d mineral %d amount %.0f scaled %d]", Field<uint8_t>(f, PlanetFeature_FeatureType),
                          Field<uint8_t>(f, PlanetFeature_MineralType), Field<float>(f, PlanetFeature_Amount), Field<int32_t>(f, PlanetFeature_ScaledAmount));
            line += buf;
            ++shown;
        }
        if (!shown) line += " no features";
    }
    return line + "; mode " + std::to_string(eb.CurrentGameMode());
}


// v0.19.150 (ME2 QA 001139: a blind recipe can't fly the ship into a planet's orbit): `galaxy objects` lists the galaxy camera's
// system-view actors (m_pDynamicObjects) with their places, and its centre / crosshair / camera / selected objects;
// `galaxy orbit <name part>` puts the ship (m_pCenterObject) on the nearest dynamic actor whose path or planet name contains it, selects it
// (m_pSelectedObject, m_pSelectedPlanet) and calls the game's native HandleSelectPlanet (the "Enter Orbit" action, SFXGame.txt #3299)
static UObject* GalaxyCamNow() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* gm = PortGame::GameModeObject(9);
    UObject* cam = (gm && eb.IsA(gm, "SFXGameModeGalaxy")) ? Field<UObject*>(gm, GameModeGalaxy_GalaxyCam) : nullptr;
    return cam && eb.IsLiveObject(cam) && eb.IsA(cam, "BioCameraBehaviorGalaxy") ? cam : nullptr;
}

// v0.19.151 (ME2 QA 001144: 76 actors with numeric names, " Circle" twins, no planet named): sorted by distance from the ship (the
// centre object), " Circle" twins left out, and each actor's planet named where a BioPlanet's TableID is the actor's number
namespace PortGame { std::string GalaxyObjectName(UObject* obj); std::string GalaxyStringRef(int32_t ref); }   // PortGameLE2.cpp (a galaxy map object's shown name)
static std::string PlanetNameForActor(UObject* actor) {
    // v0.19.152 (ME2 QA 001152: no TableID matched): the actors' numeric names (356663 = Bekenstein, the selected one) are in the
    // range of the game's string refs, so the number is read as one (SFXGame.GetSimpleString); a BioPlanet whose TableID is that
    // number is the fallback
    EngineBridge& eb = EngineBridge::Get();
    const char* n = actor && eb.IsLiveObject(actor) ? eb.Name(actor) : nullptr;
    if (!n || !isdigit(static_cast<unsigned char>(n[0]))) return {};
    const int id = std::atoi(n);
    const std::string shown = PortGame::GalaxyStringRef(id);
    if (!shown.empty()) return shown;
    TArray<UObject*>* objs = eb.GObjects();
    UClass* cls = eb.FindClass("BioPlanet");
    for (int32_t i = 0; cls && objs && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !eb.IsA(o, cls) || eb.IsPendingKill(o)) continue;
        if (Field<int32_t>(o, GalaxyMapObject_TableID) != id) continue;
        const std::string name = PortGame::GalaxyObjectName(o);
        return name.empty() ? std::string(eb.Name(o)) : name;
    }
    return {};
}

static void GalaxyObjects(const std::string& filter, AActor** match) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* cam = GalaxyCamNow();
    if (!cam) { Log("Probe: galaxy objects: no galaxy camera (mode " + std::to_string(eb.CurrentGameMode()) + ")"); return; }
    auto at = [&](UObject* o) { return o && eb.IsLiveObject(o) && eb.IsA(o, "Actor") ? eb.Location(static_cast<AActor*>(o)) : FVector(); };
    auto nm = [&](UObject* o) {
        if (!o || !eb.IsLiveObject(o)) return std::string("none");
        char b[96];
        const FVector l = at(o);
        std::snprintf(b, sizeof(b), " at (%.0f %.0f %.0f)", l.X, l.Y, l.Z);
        return eb.NameWithNumber(o) + " (" + eb.Name(eb.ClassOf(o)) + ")" + b;
    };
    UObject* centre = Field<UObject*>(cam, GalaxyCam_CenterObject);
    if (!match) {
        Log("Probe: galaxy objects: state " + std::to_string(Field<int32_t>(cam, GalaxyCam_CurrentState)) + ", centre " + nm(centre) +
            ", crosshair " + nm(Field<UObject*>(cam, GalaxyCam_CrossHairObject)) + ", camera " + nm(Field<UObject*>(cam, GalaxyCam_CameraObject)) +
            ", selected " + nm(Field<UObject*>(cam, GalaxyCam_SelectedObject)) + " [" + PlanetNameForActor(Field<UObject*>(cam, GalaxyCam_SelectedObject)) +
            "], selected planet " + nm(Field<UObject*>(cam, GalaxyCam_SelectedPlanet)));
    }
    const FVector c = at(centre);
    struct Row { UObject* o; float d; std::string planet; };
    std::vector<Row> rows;
    auto& objs = Field<TArray<UObject*>>(cam, GalaxyCam_DynamicObjects);
    const std::string f = Lower(filter);
    for (int i = 0; objs.Data && i < objs.Count && i < 400; ++i) {
        UObject* o = objs.Data[i];
        if (!o || !eb.IsLiveObject(o) || !eb.IsA(o, "Actor")) continue;
        const std::string path = eb.FullPath(o, 12);
        if (path.find(" Circle") != std::string::npos || path.find("Circle") != std::string::npos) continue;
        const std::string planet = PlanetNameForActor(o);
        if (!f.empty() && Lower(path).find(f) == std::string::npos && Lower(planet).find(f) == std::string::npos) continue;
        rows.push_back({ o, (at(o) - c).Size(), planet });
    }
    std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.d < b.d; });
    if (match) { if (!rows.empty()) *match = static_cast<AActor*>(rows[0].o); return; }
    int shown = 0;
    for (const Row& r : rows) {
        if (++shown > 40) break;
        char b[48];
        std::snprintf(b, sizeof(b), " %.0f from the ship", r.d);
        Log("Probe: galaxy objects: " + nm(r.o) + b + (r.planet.empty() ? std::string() : " = planet '" + r.planet + "'") + " " + eb.FullPath(r.o, 12));
    }
    Log("Probe: galaxy objects: " + std::to_string(objs.Count) + " dynamic object(s), " + std::to_string(rows.size()) + " without Circle twins" +
        (f.empty() ? "" : " matching '" + filter + "'") + ", nearest first, " + std::to_string(std::min<int>(shown, 40)) + " listed");
}

static void GalaxyOrbit(const std::string& name) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* cam = GalaxyCamNow();
    if (!cam || name.empty()) { Log("Probe: galaxy orbit <name part>: " + std::string(cam ? "no name" : "no galaxy camera")); return; }
    AActor* target = nullptr;
    GalaxyObjects(name, &target);
    if (!target) { Log("Probe: galaxy orbit: no dynamic object matches '" + name + "' (see `galaxy objects`)"); return; }
    AActor* ship = Field<AActor*>(cam, GalaxyCam_CenterObject);
    const FVector at = eb.Location(target);
    bool moved = false;
    if (ship && eb.IsLiveObject(ship) && eb.IsA(ship, "Actor")) {
        Parms::SetLocation sl{ { at.X, at.Y, at.Z }, 0 };
        moved = eb.Call(ship, "SetLocation", "Actor", &sl) && sl.ReturnValue != 0;
    }
    Field<UObject*>(cam, GalaxyCam_SelectedObject) = target;
    Field<UObject*>(cam, GalaxyCam_SelectedPlanet) = target;
    Parms::BoolReturn r{};
    const bool called = eb.Call(cam, "HandleSelectPlanet", "BioCameraBehaviorGalaxy", &r);
    Log("Probe: galaxy orbit " + name + ": " + eb.FullPath(target, 12) + ", ship " + (ship ? eb.NameWithNumber(ship) : std::string("none")) +
        (moved ? " moved there" : " NOT moved") + ", HandleSelectPlanet " + (called ? (r.ReturnValue ? "true" : "false") : std::string("call FAILED")) +
        "; state now " + std::to_string(Field<int32_t>(cam, GalaxyCam_CurrentState)));
}


// v0.19.154 (ME2 QA 001184: Return in orbit lands at once, natively; no TravelConfirm and no landing script in ProcessEvent).
// BioPlanet.MapName (SDK LE2 +0xC0) names the map a landing loads and only native code reads it (SFXGame.txt has no script use), so
// the test: with every planet's MapName empty, does a landing do nothing? `galaxy landblock state` lists the planets with a map.
static void GalaxyLandEvents(bool on, std::vector<Stage1Probe::LandEvent>& events);
static void GalaxyLandBlock(const std::string& what, std::vector<Stage1Probe::LandBlocked>& blocked, std::vector<Stage1Probe::LandEvent>& events) {
    EngineBridge& eb = EngineBridge::Get();
    TArray<UObject*>* objs = eb.GObjects();
    UClass* cls = eb.FindClass("BioPlanet");
    if (!objs || !cls) { Log("Probe: galaxy landblock: no BioPlanet class loaded here"); return; }
    if (what == "off") {
        int back = 0, skipped = 0;
        for (const auto& b : blocked) {
            if (!eb.IsLiveAt(b.planet, b.gobj)) { ++skipped; continue; }
            FStringRaw& s = Field<FStringRaw>(b.planet, BioPlanet_MapName);
            if (s.Data == b.data && s.Count == 0) { s.Count = b.count; ++back; } else ++skipped;
        }
        Log("Probe: galaxy landblock off: " + std::to_string(back) + " planet map name(s) back, " + std::to_string(skipped) + " skipped (gone or changed)");
        blocked.clear();
        GalaxyLandEvents(false, events);
        return;
    }
    int listed = 0, done = 0;
    for (int32_t i = 0; i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !eb.IsA(o, cls) || eb.IsPendingKill(o)) continue;
        FStringRaw& s = Field<FStringRaw>(o, BioPlanet_MapName);
        if (s.Count <= 1 || !s.Data || s.Count > 128) continue;
        if (what == "on") {
            bool known = false;
            for (const auto& b : blocked) if (b.planet == o) known = true;
            if (known) continue;
            blocked.push_back({ o, i, s.Data, s.Count });
            if (done < 8) Log("Probe: galaxy landblock: " + PortGame::GalaxyObjectName(o) + " (" + eb.NameWithNumber(o) + ") map '" + EngineBridge::FStringToUtf8(s) + "' emptied");
            s.Count = 0;
            ++done;
        } else if (++listed <= 40) {
            Log("Probe: galaxy landblock state: " + PortGame::GalaxyObjectName(o) + " (" + eb.NameWithNumber(o) + ") map '" + EngineBridge::FStringToUtf8(s) + "'");
        }
    }
    if (what == "on") {
        Log("Probe: galaxy landblock on: " + std::to_string(done) + " planet map name(s) emptied (" + std::to_string(blocked.size()) + " held); `galaxy landblock off` puts them back");
        GalaxyLandEvents(true, events);
    }
    else Log("Probe: galaxy landblock state: " + std::to_string(listed) + " planet(s) with a map here, " + std::to_string(blocked.size()) + " held empty");
}

// v0.19.155: every BioSeqEvt_GalaxyMap whose sEvent is "PlanetLanding": its output links off (flags kept) or back on
static void GalaxyLandEvents(bool on, std::vector<Stage1Probe::LandEvent>& events) {
    EngineBridge& eb = EngineBridge::Get();
    if (!on) {
        int back = 0;
        for (const auto& le : events) {
            if (!eb.IsLiveAt(le.evt, le.gobj)) continue;
            auto& outs = Field<TArrayRaw>(le.evt, SeqOp_OutputLinks);
            uint8_t* d = static_cast<uint8_t*>(outs.Data);
            for (int i = 0; d && i < outs.Count && i < static_cast<int>(le.savedFlags.size()); ++i)
                *reinterpret_cast<uint32_t*>(d + static_cast<size_t>(i) * SeqOutputLink_Stride + SeqOutputLink_Flags) = le.savedFlags[i];
            ++back;
        }
        if (!events.empty()) Log("Probe: galaxy landblock off: " + std::to_string(back) + " PlanetLanding event(s) back on");
        events.clear();
        return;
    }
    TArray<UObject*>* objs = eb.GObjects();
    UClass* cls = eb.FindClass("BioSeqEvt_GalaxyMap");
    for (int32_t i = 0; cls && objs && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !eb.IsA(o, cls) || eb.IsPendingKill(o) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        const std::string ev = EngineBridge::FStringToUtf8(Field<FStringRaw>(o, GalaxyMapEvt_sEvent));
        if (ev != "PlanetLanding") continue;
        bool known = false;
        for (const auto& le : events) if (le.evt == o) known = true;
        if (known) continue;
        Stage1Probe::LandEvent le{ o, i, {}, Field<int32_t>(o, SeqEvent_TriggerCount) };
        auto& outs = Field<TArrayRaw>(o, SeqOp_OutputLinks);
        uint8_t* d = static_cast<uint8_t*>(outs.Data);
        for (int k = 0; d && k < outs.Count && k < 8; ++k) {
            uint32_t& f = *reinterpret_cast<uint32_t*>(d + static_cast<size_t>(k) * SeqOutputLink_Stride + SeqOutputLink_Flags);
            le.savedFlags.push_back(f);
            f |= SeqOutputLink_bDisabled;
        }
        Log("Probe: galaxy landblock: " + eb.FullPath(o, 12) + " (PlanetLanding, count " + std::to_string(le.count) + "): " +
            std::to_string(le.savedFlags.size()) + " output link(s) off");
        events.push_back(std::move(le));
    }
    if (events.empty()) Log("Probe: galaxy landblock: no PlanetLanding event loaded here");
}

void Stage1Probe::LandWatchTick() {
    EngineBridge& eb = EngineBridge::Get();
    for (auto& le : m_landEvents) {
        if (!eb.IsLiveAt(le.evt, le.gobj)) continue;
        const int32_t c = Field<int32_t>(le.evt, SeqEvent_TriggerCount);
        if (c == le.count) continue;
        Log("Probe: galaxy landblock: " + eb.NameWithNumber(le.evt) + " fired (count " + std::to_string(le.count) + " -> " + std::to_string(c) +
            "), parameter '" + eb.FNameToString(Field<FNameRaw>(le.evt, GalaxyMapEvt_EventParameter)) + "', mode " + std::to_string(eb.CurrentGameMode()) +
            "; its outputs are off, so its chain didn't run");
        le.count = c;
    }
}

// v0.21.130 (me2-qa 003125: the watcher's clicks never reached the cluster view, so the 15 Dec #2 out-of-fuel swing had no repro).
// The PC galaxy handler's own "back" (SFXGame.txt #19998 BioSFHandler_PCGalaxyMap.HandleInputEvent): BUTTON_B_RELEASE in the cluster,
// system or planet view (m_nCurrentState 2/3/4) calls oPanel.InvokeMethod("fakeRightClick"), the panel's right click, which goes one
// view up. `galaxy cluster` makes that call; `galaxy state` logs the camera; `galaxy stick <x> <y> [s]` holds the handler's left stick
// (m_fLeftStickX/Y, the gamepad path) for s seconds and logs the ship each second (does the native flight follow it?).
static UObject* GalaxyHandlerNow() {
    EngineBridge& eb = EngineBridge::Get();
    TArray<UObject*>* objs = eb.GObjects();
    UClass* cls = eb.FindClass("BioSFHandler_GalaxyMap");
    for (int32_t i = 0; cls && objs && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !eb.IsA(o, cls) || eb.IsPendingKill(o)) continue;
        const char* n = eb.Name(o);
        if (n && std::strncmp(n, "Default__", 9) == 0) continue;
        UObject* panel = Field<UObject*>(o, SFHandler_Panel);
        if (panel && eb.IsLiveObject(panel) && eb.IsA(panel, "BioSFPanel")) return o;
    }
    return nullptr;
}

static std::string GalaxyCamLine(UObject* cam) {
    EngineBridge& eb = EngineBridge::Get();
    if (!cam) return "no galaxy camera (mode " + std::to_string(eb.CurrentGameMode()) + ")";
    auto nm = [&](UObject* o) {
        if (!o || !eb.IsLiveObject(o)) return std::string("none");
        const std::string shown = PortGame::GalaxyObjectName(o);
        return eb.NameWithNumber(o) + (shown.empty() ? std::string() : " '" + shown + "'");
    };
    UObject* ship = Field<UObject*>(cam, GalaxyCam_CenterObject);
    const FVector at = ship && eb.IsLiveObject(ship) && eb.IsA(ship, "Actor") ? eb.Location(static_cast<AActor*>(ship)) : FVector();
    const FVector dir = Field<FVector>(cam, GalaxyCam_ShipDesiredDirection);
    UObject* inv = GalaxyInventory();
    char b[256];
    std::snprintf(b, sizeof(b), "; ship at (%.0f %.0f %.0f) speed %.1f, wanted direction (%.2f %.2f %.2f), fuel %.1f",
                  at.X, at.Y, at.Z, Field<float>(cam, GalaxyCam_ShipMovementSpeed), dir.X, dir.Y, dir.Z,
                  inv ? Field<float>(inv, SFXInventoryManager_CurrentFuel) : -1.0f);
    return "state " + std::to_string(Field<int32_t>(cam, GalaxyCam_CurrentState)) + " (2 cluster, 3 system, 4 planet), cluster " +
           nm(Field<UObject*>(cam, GalaxyCam_CurrentCluster)) + ", system " + nm(Field<UObject*>(cam, GalaxyCam_CurrentSystem)) +
           ", selected " + nm(Field<UObject*>(cam, GalaxyCam_SelectedObject)) + " [" + PlanetNameForActor(Field<UObject*>(cam, GalaxyCam_SelectedObject)) +
           "], selected system " + nm(Field<UObject*>(cam, GalaxyCam_SelectedSystem)) + ", relay " + nm(Field<UObject*>(cam, GalaxyCam_MassRelayObject)) + b;
}

void Stage1Probe::GalaxyStickTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* h = GalaxyHandlerNow();
    const bool done = now >= m_stickUntilMs || !h;
    if (h) {
        Field<float>(h, GalaxyHandler_LeftStickX) = done ? 0.0f : m_stickX;
        Field<float>(h, GalaxyHandler_LeftStickY) = done ? 0.0f : m_stickY;
    }
    if (done) {
        m_stickUntilMs = 0;
        Log(std::string("Probe: galaxy stick: ") + (h ? "done, stick back to 0; " : "the galaxy handler went; ") + GalaxyCamLine(GalaxyCamNow()));
        return;
    }
    if (now < m_stickNextMs) return;
    m_stickNextMs = now + 1000.0;
    Log("Probe: galaxy stick: " + GalaxyCamLine(GalaxyCamNow()) + ", mode " + std::to_string(eb.CurrentGameMode()));
}

void Stage1Probe::Galaxy(const std::string& args) {
    std::istringstream in(args);
    std::string what;
    in >> what;
    what = Lower(what);
    EngineBridge& eb = EngineBridge::Get();
    if (what == "give") {
        int res = -1, amount = 0;
        in >> res >> amount;
        UObject* inv = GalaxyInventory();
        if (!inv || res < 0 || res > 9) { Log("Probe: galaxy give <resource 0-9> <amount>: " + std::string(inv ? "bad resource" : "no inventory")); return; }
        Parms::AdjustResource p{};
        p.eInvResType = static_cast<uint8_t>(res);
        p.Amount = amount;
        p.bShowNotification = 1;
        const bool ok = eb.Call(inv, "AdjustResource", "SFXInventoryManager", &p);
        Log("Probe: galaxy give " + std::to_string(res) + " " + std::to_string(amount) + ": AdjustResource " + (ok ? "called" : "FAILED") + "; now " + GalaxyLine());
        return;
    }
    // v0.19.158 (ME2 QA 001213: the relay can't hold the right mouse button, so the scanner never scanned and a probe click launched
    // nothing). The held button drives SFXGameModeOrbital's exec functions (dump SFXGame.txt #25157 StartScanning, #25160 StopScanning,
    // #25186 LaunchProbe: launches only while Scanning, at the reticle, spends resource 8 and signals BioSeqAct_OrbitalGame). They're
    // called here on the orbital mode (game mode 10) as the key binds would.
    if (what == "scan" || what == "launch") {
        std::string a;
        in >> a;
        a = Lower(a);
        UObject* om = PortGame::GameModeObject(10);
        if (!om || !eb.IsLiveObject(om) || !eb.IsA(om, "SFXGameModeOrbital")) { Log("Probe: galaxy " + what + ": no SFXGameModeOrbital (open the scanner first)"); return; }
        const char* fn = what == "launch" ? "LaunchProbe" : (a == "off" ? "StopScanning" : "StartScanning");
        struct { uint8_t pad[0x80]; } p{};   // no parameters; room for the locals
        const bool ok = eb.Call(om, fn, "SFXGameModeOrbital", &p);
        Log("Probe: galaxy " + what + (a.empty() ? std::string() : " " + a) + ": " + fn + " " + (ok ? "called" : "FAILED") + " on " +
            eb.NameWithNumber(om) + ", mode " + std::to_string(eb.CurrentGameMode()) + "; now " + GalaxyLine());
        return;
    }
    // v0.21.69 (B3, me2-qa: a fuel depot purchase, credits taken once): the depot button's path (BioSFHandler_GalaxyMap.BuyFuel ->
    // SFXGameModeGalaxy.StartFuel, BuyFuel repeated every 0.1 s while held, StopFuel; SFXGame.txt #18379, #24942-#24946). BuyFuel adds
    // 25 fuel and takes 25 credits per call, only in a system view (m_nCurrentState 3) with the depot selected. `galaxy buyfuel [n]`
    // selects the system's depot (m_pDepotObject) and makes n calls (default 4, at most 40; stops when BuyFuel says no). On a client
    // the credits go through the host like any purchase of its own (StoreCredits): judge res.credits on both screens afterwards.
    // v0.21.126 (the 15 Dec people session, ME2 #2: out of fuel, the ship flew off and swung back and forth until the game was restarted):
    // `galaxy setfuel <n>` writes our pawn's SFXInventoryManager.CurrentFuel (the depot's fuel, GalaxyLE2), so a flight runs out on purpose
    if (what == "setfuel") {
        float n = 0.0f;
        in >> n;
        UObject* pc = eb.PC();
        UObject* pawn = pc ? Field<UObject*>(pc, Controller_Pawn) : nullptr;
        UObject* inv = pawn && eb.IsLiveObject(pawn) ? Field<UObject*>(pawn, Pawn_InvManager) : nullptr;
        if (!inv || !eb.IsLiveObject(inv) || !eb.IsA(inv, "SFXInventoryManager")) { Log("Probe: galaxy setfuel: no SFXInventoryManager on our pawn"); return; }
        float& fuel = Field<float>(inv, SFXInventoryManager_CurrentFuel);
        const float was = fuel;
        fuel = std::max(0.0f, std::min(n, 10000.0f));
        char line[160];
        snprintf(line, sizeof(line), "Probe: galaxy setfuel: CurrentFuel %.1f -> %.1f on %s", was, fuel, eb.NameWithNumber(pawn).c_str());
        Log(line);
        return;
    }
    if (what == "buyfuel") {
        int n = 4;
        in >> n;
        n = std::max(1, std::min(n, 40));
        UObject* gm = PortGame::GameModeObject(9);
        UObject* cam = GalaxyCamNow();
        if (!gm || !eb.IsLiveObject(gm) || !eb.IsA(gm, "SFXGameModeGalaxy") || !cam) { Log("Probe: galaxy buyfuel: no galaxy map open (mode " + std::to_string(eb.CurrentGameMode()) + ")"); return; }
        const int32_t state = Field<int32_t>(cam, GalaxyCam_CurrentState);
        UObject* depot = Field<UObject*>(cam, GalaxyCam_DepotObject);
        if (state != 3 || !depot || !eb.IsLiveObject(depot)) {
            Log("Probe: galaxy buyfuel: needs a system view with a fuel depot (camera state " + std::to_string(state) + ", depot " +
                (depot && eb.IsLiveObject(depot) ? eb.NameWithNumber(depot) : std::string("none")) + ")");
            return;
        }
        UObject* inv = GalaxyInventory();
        if (!inv) { Log("Probe: galaxy buyfuel: no inventory"); return; }
        const std::string before = GalaxyLine();
        const float fuel0 = Field<float>(inv, SFXInventoryManager_CurrentFuel);
        Field<UObject*>(cam, GalaxyCam_SelectedObject) = depot;   // as the depot's selection
        struct { uint8_t pad[0x80]; } p{};
        eb.Call(gm, "StartFuel", "SFXGameModeGalaxy", &p);
        int calls = 0;
        for (int i = 0; i < n; ++i) {
            struct { uint32_t ReturnValue; uint8_t pad[0x7C]; } b{};
            if (!eb.Call(gm, "BuyFuel", "SFXGameModeGalaxy", &b) || !(b.ReturnValue & 1)) break;
            ++calls;
        }
        struct { uint8_t pad[0x80]; } s{};
        eb.Call(gm, "StopFuel", "SFXGameModeGalaxy", &s);
        char fb[96];
        std::snprintf(fb, sizeof fb, "%d of %d BuyFuel calls; CurrentFuel %.0f -> %.0f", calls, n, fuel0, Field<float>(inv, SFXInventoryManager_CurrentFuel));
        Log("Probe: galaxy buyfuel at " + eb.NameWithNumber(depot) + ": " + fb + "; before: " + before + "; after: " + GalaxyLine());
        return;
    }
    if (what == "state") { Log("Probe: galaxy state: " + GalaxyCamLine(GalaxyCamNow())); return; }   // v0.21.130
    if (what == "cluster") {   // v0.21.130: the game's own right click on the galaxy panel, one view up
        UObject* cam = GalaxyCamNow();
        UObject* h = GalaxyHandlerNow();
        const int32_t state = cam ? Field<int32_t>(cam, GalaxyCam_CurrentState) : -1;
        if (!cam || !h || state < 2 || state > 4) {
            Log("Probe: galaxy cluster: needs the galaxy map in a cluster, system or planet view (" + std::string(h ? "" : "no galaxy handler; ") + GalaxyCamLine(cam) + ")");
            return;
        }
        UObject* panel = Field<UObject*>(h, SFHandler_Panel);
        static wchar_t s_name[] = L"fakeRightClick";
        Parms::InvokeMethod p{};
        p.sMethodName = { s_name, 15, 15 };   // with the terminating zero, as FStrings count
        const bool ok = eb.Call(panel, "InvokeMethod", "BioSFPanel", &p);
        Log("Probe: galaxy cluster: " + eb.NameWithNumber(h) + " panel InvokeMethod(fakeRightClick) " + (ok ? "called" : "FAILED") +
            " from state " + std::to_string(state) + "; now " + GalaxyCamLine(cam) + " (the view changes over the next frames: `galaxy state`)");
        return;
    }
    if (what == "stick") {   // v0.21.130
        float x = 0, y = 0;
        double secs = 5.0;
        in >> x >> y >> secs;
        if (!GalaxyHandlerNow() || !GalaxyCamNow()) { Log("Probe: galaxy stick: no galaxy map open (mode " + std::to_string(eb.CurrentGameMode()) + ")"); return; }
        m_stickX = std::max(-1.0f, std::min(x, 1.0f));
        m_stickY = std::max(-1.0f, std::min(y, 1.0f));
        const double now = EngineBridge::NowMs();
        m_stickUntilMs = now + std::max(0.5, std::min(secs > 0 ? secs : 5.0, 60.0)) * 1000.0;
        m_stickNextMs = now;
        char b[96];
        std::snprintf(b, sizeof(b), "Probe: galaxy stick %.2f %.2f for %.1f s: ", m_stickX, m_stickY, (m_stickUntilMs - now) / 1000.0);
        Log(b + GalaxyCamLine(GalaxyCamNow()));
        return;
    }
    if (what == "off") { m_galaxyUntilMs = 0; Log("Probe: galaxy watch: off"); return; }
    if (what == "objects") { std::string f; in >> f; GalaxyObjects(f, nullptr); return; }   // v0.19.150
    if (what == "landblock") { std::string f; in >> f; GalaxyLandBlock(Lower(f), m_landBlocked, m_landEvents); return; }   // v0.19.154
    // v0.19.152 (ME2 QA 001154): the forced orbit (ship moved, selection set, HandleSelectPlanet) left the host's map black until quit;
    // off. `galaxy orbit force <name>` still runs it, for a run that means to
    if (what == "orbit") {
        std::string f;
        in >> f;
        if (Lower(f) != "force") { Log("Probe: galaxy orbit is off: it left the map black (QA 001154); `galaxy orbit force <name>` runs it anyway"); return; }
        in >> f;
        GalaxyOrbit(f);
        return;
    }
    if (what == "watch" || what.empty()) {
        double secs = 60.0;
        in >> secs;
        const double now = EngineBridge::NowMs();
        m_galaxyUntilMs = now + std::max(1.0, std::min(secs > 0 ? secs : 60.0, 600.0)) * 1000.0;
        m_galaxyNextMs = now;
        m_galaxyLast.clear();
        Log("Probe: galaxy watch for " + std::to_string(static_cast<int>((m_galaxyUntilMs - now) / 1000.0)) + " s: " + GalaxyLine());
        return;
    }
    Log("Probe: galaxy [watch [s] | off | give <resource 0-9> <amount> | scan [off] | launch | objects [filter] | orbit force <name part> | landblock on|off|state | buyfuel [n] | setfuel <n> | state | cluster | stick <x> <y> [s]]");
}

void Stage1Probe::GalaxyTick(double now) {
    if (now >= m_galaxyUntilMs) { Log("Probe: galaxy watch: done"); m_galaxyUntilMs = 0; return; }
    if (now < m_galaxyNextMs) return;
    m_galaxyNextMs = now + 500.0;
    const std::string s = GalaxyLine();
    if (s != m_galaxyLast) { Log("Probe: galaxy watch: " + s); m_galaxyLast = s; }
}

// v0.19.116 (O6, ME3's PowerPets for ME2; research first, BACKPORT_ME3_2026-11-05). The ME2 dump: the Combat Drone is an
// SFXPawn_EngineerCombatDrone (Tali's _Tali, rocket and tech kin) spawned by BioCombatDroneScript.StartPhase(RELEASE) ->
// SpawnDrone, its Caster the casting pawn. A client's fake of the host's cast (PortCastFx) swallows only OnImpact and
// EffectUnapply, so its StartPhase may spawn a live drone of our own. This logs every drone on each copy, each second (a
// line only when something changed, or every 5 s).
// v0.19.122 (the user's decision 8 Nov: ME2 works its research items O1 and O2). The game's native code isn't in the text dumps
// and the exe is encrypted on disk, so these read it from our own process:
//   native image                  the main module as loaded (all sections) -> Logs\<Mod>.image.bin, plus its section table
//   native vtable <a> [<b>]       the first 160 vtable slots of object <a> as RVAs; with <b> (e.g. its parent class's default
//                                 object) only the slots that differ, i.e. what <a>'s class overrides
// An object is named by a FullPath or name fragment (case-insensitive; the first live match), or "Default__<Class>".
// Offline: disassemble the RVAs in the image with capstone.
static UObject* NativeFind(const std::string& filter) {
    EngineBridge& eb = EngineBridge::Get();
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
        std::string a = wantDefault ? std::string(n) : eb.FullPath(o, 12);
        for (char& c : a) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
        if (wantDefault ? a == f : a.find(f) != std::string::npos) return o;
    }
    return nullptr;
}

void Stage1Probe::Native(const std::string& args) {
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
            // each page read only if committed and readable (VirtualQuery), so a guard or no-access page can't fault us
            for (size_t off = 0; off < sz; off += 0x1000) {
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
        char line[160];
        snprintf(line, sizeof(line), "Probe: native image: base 0x%llx, size 0x%zx, %zu bytes copied, %zu written to <Logs>\\%ls.image.bin; sections:",
                 static_cast<unsigned long long>(base), imageSize, copied, wrote, ME_COOP_MOD_NAME_W);
        Log(line + sections);
        return;
    }
    if (what == "vtable") {
        EngineBridge& eb = EngineBridge::Get();
        UObject* oa = NativeFind(a);
        UObject* ob = b.empty() ? nullptr : NativeFind(b);
        if (!oa || (!b.empty() && !ob)) { Log("Probe: native vtable: no object matches '" + (oa ? b : a) + "'"); return; }
        auto vt = [&](UObject* o) { return *reinterpret_cast<const uintptr_t* const*>(o); };
        const uintptr_t* va = vt(oa);
        const uintptr_t* vb = ob ? vt(ob) : nullptr;
        auto rva = [&](uintptr_t p) -> long long { return (p >= base && p < base + imageSize) ? static_cast<long long>(p - base) : -1; };
        std::string out;
        int shown = 0;
        for (int i = 0; i < 160; ++i) {
            if (!IsValidReadPtr(va + i, sizeof(uintptr_t)) || (vb && !IsValidReadPtr(vb + i, sizeof(uintptr_t)))) break;
            const uintptr_t x = va[i];
            if (rva(x) < 0) break;   // past the table's end
            if (vb && vb[i] == x) continue;
            char e[48];
            snprintf(e, sizeof(e), " [%d]0x%llx", i, rva(x));
            out += e;
            ++shown;
        }
        char line[200];
        snprintf(line, sizeof(line), "Probe: native vtable %s (%s), vtable at RVA 0x%llx%s: %d slots%s:",
                 eb.NameWithNumber(oa).c_str(), eb.Name(eb.ClassOf(oa)), rva(reinterpret_cast<uintptr_t>(va)),
                 ob ? (" vs " + eb.NameWithNumber(ob)).c_str() : "", shown, ob ? " that differ" : "");
        Log(line + out);
        return;
    }
    Log("Probe: native image | vtable <object> [<object to compare>]");
}

void Stage1Probe::PetWatch(const std::string& args) {
    std::istringstream in(args);
    std::string what;
    in >> what;
    if (Lower(what) == "off") { if (m_petUntilMs > 0) Log("Probe: pets: off"); m_petUntilMs = 0; return; }
    const double secs = what.empty() ? 60.0 : std::atof(what.c_str());
    const double now = EngineBridge::NowMs();
    m_petUntilMs = now + std::max(1.0, std::min(secs > 0 ? secs : 60.0, 600.0)) * 1000.0;
    m_petNextMs = now;
    m_petLast.clear();
    Log("Probe: pets: watching the drones for " + std::to_string(static_cast<int>((m_petUntilMs - now) / 1000.0)) + " s");
}

void Stage1Probe::PetWatchTick(double now) {
    if (now >= m_petUntilMs) { Log("Probe: pets: done"); m_petUntilMs = 0; return; }
    if (now < m_petNextMs) return;
    m_petNextMs = now + 1000.0;
    static double s_lastLineMs = 0;
    EngineBridge& eb = EngineBridge::Get();
    auto nm = [&](UObject* o) { return o && eb.IsLiveObject(o) ? eb.NameWithNumber(o) + " (" + eb.Name(eb.ClassOf(o)) + ")" : std::string("none"); };
    std::string body, sig;
    int n = 0;
    for (APawn* d : eb.CollectPawns()) {
        if (!eb.IsA(d, "SFXPawn_EngineerCombatDrone")) continue;
        ++n;
        const float hp = eb.GetHealth(d);
        const FVector l = eb.Location(d);
        char buf[160];
        std::snprintf(buf, sizeof(buf), " at (%.0f %.0f %.0f), health %.0f, physics %d%s", l.X, l.Y, l.Z, hp, Field<uint8_t>(d, Actor_Physics),
                      (Field<uint32_t>(d, Actor_HiddenFlags) & Actor_bHidden) ? ", hidden" : "");
        UObject* owner = Field<UObject*>(d, Actor_OwnerField);
        UObject* inst = Field<UObject*>(d, Actor_InstigatorField);
        const std::string who = eb.NameWithNumber(d);
        body += "; " + nm(d) + ", tag " + eb.FNameToString(eb.TagOf(d)) + ", owner " + nm(owner) + ", instigator " + nm(inst) +
                ", controller " + nm(eb.ControllerOf(d)) + buf;
        sig += who + "|" + nm(eb.ControllerOf(d)) + ";";
    }
    if (sig == m_petLast && now - s_lastLineMs < 5000.0) return;
    m_petLast = sig;
    s_lastLineMs = now;
    Log("Probe: pets: " + std::to_string(n) + " drone(s)" + body);
}

void Stage1Probe::AnimWatch(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    std::istringstream in(args);
    std::string what, word;
    double secs = 0;
    in >> what;
    m_animMore.clear();   // v0.21.219: animwatch <pawn> [<pawn> ...] [s]
    while (in >> word) {
        if (word.find_first_not_of("0123456789.") == std::string::npos) { secs = atof(word.c_str()); break; }
        APawn* q = FindPawn(word);
        if (q) m_animMore.push_back({ q, eb.Location(q) });
        else Log("Probe: animwatch: no pawn called '" + word + "' here");
    }
    if (Lower(what) == "off") { if (m_animUntilMs > 0) Log("Probe: animwatch: off"); m_animUntilMs = 0; m_animPawn = nullptr; return; }
    APawn* p = FindPawn(what);
    if (!p) { Log("Probe: animwatch <tag|name|player|shepard|off> [s]: no pawn called '" + what + "' here"); return; }
    const double now = EngineBridge::NowMs();
    m_animPawn = p;
    m_animEpoch = eb.WorldEpoch();
    m_animUntilMs = now + std::max(1.0, std::min(secs > 0 ? secs : 30.0, 180.0)) * 1000.0;
    m_animNextMs = now;
    m_animLastMs = now;
    m_animLast = eb.Location(p);
    UObject* mesh = Field<UObject*>(p, Pawn_Mesh);
    UObject* root = (mesh && eb.IsLiveObject(mesh) && eb.IsA(mesh, "SkeletalMeshComponent")) ? Field<UObject*>(mesh, SkelMeshComp_Animations) : nullptr;
    Log("Probe: animwatch " + eb.NameWithNumber(p) + " (" + eb.Name(eb.ClassOf(p)) + ", controller " +
        (eb.ControllerOf(p) ? std::string(eb.Name(eb.ClassOf(eb.ControllerOf(p)))) : std::string("none")) + ", anim tree " +
        (root && eb.IsLiveObject(root) ? eb.NameWithNumber(root) + " (" + eb.Name(eb.ClassOf(root)) + ")" : std::string("none")) + ") for " +
        std::to_string(static_cast<int>((m_animUntilMs - now) / 1000.0)) + " s");
}

void Stage1Probe::AnimWatchTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* p = m_animPawn;
    if (now >= m_animUntilMs || !p || eb.WorldEpoch() != m_animEpoch || !eb.IsLiveObject(p) || eb.IsPendingKill(p)) {
        Log(std::string("Probe: animwatch: ") + (now >= m_animUntilMs ? "done" : "stopped (the pawn is gone)"));
        m_animUntilMs = 0;
        m_animPawn = nullptr;
        return;
    }
    if (now < m_animNextMs) return;
    m_animNextMs = now + (m_animMore.empty() ? 500.0 : 1000.0);
    const double dt = std::max(0.001, (now - m_animLastMs) / 1000.0);
    m_animLastMs = now;
    AnimWatchLine(p, m_animLast, dt);
    for (auto& [q, last] : m_animMore)
        if (eb.IsLiveObject(q) && !eb.IsPendingKill(q)) AnimWatchLine(q, last, dt);
}

void Stage1Probe::AnimWatchLine(APawn* p, FVector& last, double dt) {
    EngineBridge& eb = EngineBridge::Get();
    const FVector l = eb.Location(p);
    FVector d = l - last;
    d.Z = 0;
    const double moved = d.Size() / dt;
    last = l;
    const FVector v = Field<FVector>(p, Actor_Velocity);
    char b[200];
    snprintf(b, sizeof b, ": at (%.0f, %.0f, %.0f), moved %.0f u/s, velocity %.0f, physics %u, hidden %d, controller %s",
             l.X, l.Y, l.Z, moved, v.Size(), Field<uint8_t>(p, Actor_Physics), (Field<uint32_t>(p, Actor_HiddenFlags) & Actor_bHidden) ? 1 : 0,
             eb.ControllerOf(p) ? eb.Name(eb.ClassOf(eb.ControllerOf(p))) : "none");
    std::string seqs, lists;
    int nSeq = 0, nList = 0, visited = 0;
    UObject* mesh = Field<UObject*>(p, Pawn_Mesh);
    UObject* root = (mesh && eb.IsLiveObject(mesh) && eb.IsA(mesh, "SkeletalMeshComponent")) ? Field<UObject*>(mesh, SkelMeshComp_Animations) : nullptr;
    std::vector<std::pair<UObject*, int>> stack;
    std::vector<UObject*> seen;
    if (root && eb.IsLiveObject(root)) stack.push_back({ root, 0 });
    while (!stack.empty() && visited < 600) {
        auto [n, depth] = stack.back();
        stack.pop_back();
        if (!n || std::find(seen.begin(), seen.end(), n) != seen.end() || !eb.IsLiveObject(n)) continue;
        seen.push_back(n);
        ++visited;
        const float w = Field<float>(n, AnimNode_TotalWeight);
        if (w < 0.05f) continue;   // nothing under it shows
        if (eb.IsA(n, "AnimNodeSequence")) {
            if (nSeq < 8) {
                char t[96];
                snprintf(t, sizeof t, " w%.2f r%.2f t%.2f%s", w, Field<float>(n, AnimSeq_Rate), Field<float>(n, AnimSeq_CurrentTime),
                         (Field<uint32_t>(n, AnimSeq_Flags) & 1) ? "" : " stopped");
                seqs += std::string(nSeq ? "; " : "") + eb.FNameToString(Field<FNameRaw>(n, AnimSeq_Name)) + t;
            }
            ++nSeq;
            continue;
        }
        if (!eb.IsA(n, "AnimNodeBlendBase") || depth > 32) continue;
        const auto& ch = Field<TArray<uint8_t>>(n, AnimBlend_Children);
        if (eb.IsA(n, "AnimNodeBlendList") && nList < 12) {
            const int ai = Field<int32_t>(n, AnimBlendList_ActiveChild);
            std::string nm = eb.FNameToString(Field<FNameRaw>(n, AnimNode_NodeName));
            if (nm.empty() || nm == "None") nm = eb.Name(eb.ClassOf(n));
            const std::string cn = (ai >= 0 && ai < ch.Count && ch.Data)
                ? eb.FNameToString(*reinterpret_cast<const FNameRaw*>(ch.Data + ai * AnimBlendChild_Size + AnimBlendChild_Name)) : std::string("?");
            char t[40];
            snprintf(t, sizeof t, " w%.2f", w);
            lists += std::string(nList ? "; " : "") + nm + " (" + eb.Name(eb.ClassOf(n)) + ") -> " + std::to_string(ai) + " " + cn + t;
            ++nList;
        }
        for (int i = ch.Count - 1; i >= 0 && ch.Data; --i)
            stack.push_back({ *reinterpret_cast<UObject* const*>(ch.Data + i * AnimBlendChild_Size + AnimBlendChild_Anim), depth + 1 });
    }
    // v0.21.219 (me2-qa 003930): is a scene's anim set on the mesh, does its node play, is the mesh drawn and where, which matinees hold it
    std::string draw;
    if (root) {
        char t[260];
        const FVector o = Field<FVector>(mesh, PrimComp_Bounds);
        UObject* beh = Field<UObject*>(p, BioPawn_Behavior);
        const bool behOk = beh && eb.IsLiveObject(beh) && eb.IsA(beh, "BioPawnBehavior");
        UObject* wi = eb.WorldInfo();
        snprintf(t, sizeof t, "; drawn %.1f s ago around (%.0f, %.0f, %.0f), component flags 0x%x, updated when not drawn %d, in a matinee %d, anim sets [",
                 wi ? Field<float>(wi, WorldInfo_TimeSeconds) - Field<float>(mesh, PrimComp_LastRenderTime) : -1.0f, o.X, o.Y, o.Z,
                 Field<uint32_t>(mesh, PrimComp_Flags) & 0x34, (Field<uint32_t>(mesh, SkelMeshComp_Flags440) & 4) ? 1 : 0,
                 behOk ? ((Field<uint32_t>(beh, PawnBehavior_Flags33C) & 4) ? 1 : 0) : -1);
        draw = t;
        const auto& sets = Field<TArray<UObject*>>(mesh, SkelMeshComp_AnimSets);
        for (int i = 0; sets.Data && i < std::min(sets.Count, 5); ++i)
            draw += (i ? " " : "") + (sets.Data[i] && eb.IsLiveObject(sets.Data[i]) ? eb.FullPath(sets.Data[i], 2) : std::string("none"));
        const FVector mt = Field<FVector>(mesh, PrimComp_Translation);   // v0.21.221
        const FVector pp = Field<FVector>(p, Actor_PrePivot);   // v0.21.222
        snprintf(t, sizeof t, "] of %d, mesh offset (%.0f, %.0f, %.0f), PrePivot (%.0f, %.0f, %.0f)", sets.Count, mt.X, mt.Y, mt.Z, pp.X, pp.Y, pp.Z);
        draw += t;
        std::vector<UObject*> todo{ root }, done;
        std::string node = "none";
        while (!todo.empty() && done.size() < 1500) {   // the scene's node, whatever its weight
            UObject* n = todo.back();
            todo.pop_back();
            if (!n || std::find(done.begin(), done.end(), n) != done.end() || !eb.IsLiveObject(n)) continue;
            done.push_back(n);
            if (eb.IsA(n, "AnimNodeSequence")) {
                if (eb.FNameToString(Field<FNameRaw>(n, AnimNode_NodeName)) != "MatineeAnim") continue;
                snprintf(t, sizeof t, " w%.2f t%.2f sequence %s", Field<float>(n, AnimNode_TotalWeight), Field<float>(n, AnimSeq_CurrentTime),
                         Field<UObject*>(n, AnimSeq_AnimSeq) ? "found" : "NOT FOUND");
                node = eb.FNameToString(Field<FNameRaw>(n, AnimSeq_Name)) + t;
                break;
            }
            if (!eb.IsA(n, "AnimNodeBlendBase")) continue;
            const auto& ch = Field<TArray<uint8_t>>(n, AnimBlend_Children);
            for (int i = 0; ch.Data && i < std::min(ch.Count, 64); ++i)
                todo.push_back(*reinterpret_cast<UObject* const*>(ch.Data + i * AnimBlendChild_Size + AnimBlendChild_Anim));
        }
        draw += ", MatineeAnim " + node;
    }
    if (UClass* giClass = eb.FindClass("InterpGroupInst")) {
        std::string held;
        const auto& latent = Field<TArray<UObject*>>(p, Actor_LatentActions);
        TArray<UObject*>* all = eb.GObjects();
        for (int i = 0; all && all->Data && i < all->Count; ++i) {
            UObject* gi = all->Data[i];
            if (!gi || !eb.IsA(gi, giClass) || Field<UObject*>(gi, InterpGroupInst_GroupActor) != p) continue;
            UObject* op = Field<UObject*>(gi, Object_Outer);
            if (!op || !eb.IsLiveObject(op) || !eb.IsA(op, "SeqAct_Interp") || !(Field<uint32_t>(op, Interp_Flags) & Interp_bIsPlaying)) continue;
            UObject* g = Field<UObject*>(gi, InterpGroupInst_Group);
            bool has = false;
            for (int k = 0; latent.Data && k < std::min(latent.Count, 32); ++k) has = has || latent.Data[k] == op;
            held += (held.empty() ? "" : "; ") + eb.NameWithNumber(op) + " group " + (g && eb.IsLiveObject(g) ? eb.FNameToString(Field<FNameRaw>(g, InterpGroup_GroupName)) : std::string("?")) +
                    (has ? "" : " (NOT in its latent actions)");
        }
        draw += "; held by [" + held + "]";
    }
    Log("Probe: animwatch " + eb.NameWithNumber(p) + b + draw + "; sequences " + std::to_string(nSeq) + " [" + seqs + "]; lists [" + lists + "]" +
        (root ? "" : " (no anim tree)"));
}

// v0.19.101 (P100-1, 000860/000861: with its velocity intact the host's copy's BioAnimNodeLocomotion still reads Idle, while the
// client's own possessed Jacob walks): which of the pawn's and its behavior's fields a real move changes. The snapshot is taken at
// the start (stand still for it), then every 0.5 s each 4-byte word from 0x60 that differs from it is logged the first time (as
// int and float), and at the end the list of changed offsets. Run it on the walking pawn and on the copy and compare.
static constexpr size_t kDiffPawnSize = 0x0AA8;   // ABioPawn (LE2 SDK: 0x05ED - 0x0AA8)
static constexpr size_t kDiffBehSize  = 0x0346;   // UBioPawnBehavior (0x01B4 - 0x0346)

void Stage1Probe::FieldDiff(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    std::istringstream in(args);
    std::string what;
    double secs = 0;
    in >> what >> secs;
    if (Lower(what) == "off") { if (m_diffUntilMs > 0) Log("Probe: fielddiff: off"); m_diffUntilMs = 0; m_diffPawn = nullptr; return; }
    APawn* p = FindPawn(what);
    if (!p || !eb.IsA(p, "BioPawn")) { Log("Probe: fielddiff <tag|name|player|off> [s]: no BioPawn called '" + what + "' here"); return; }
    UObject* beh = Field<UObject*>(p, BioPawn_Behavior);
    if (beh && (!eb.IsLiveObject(beh) || !eb.IsA(beh, "BioPawnBehavior"))) beh = nullptr;
    const double now = EngineBridge::NowMs();
    m_diffPawn = p;
    m_diffBeh = beh;
    m_diffEpoch = eb.WorldEpoch();
    m_diffUntilMs = now + std::max(2.0, std::min(secs > 0 ? secs : 20.0, 120.0)) * 1000.0;
    m_diffNextMs = now + 500.0;
    m_diffLogs = 0;
    m_diffPawnBase.assign(kDiffPawnSize / 4, 0);
    m_diffBehBase.assign(kDiffBehSize / 4, 0);
    m_diffPawnSeen.assign(kDiffPawnSize / 4, 0);
    m_diffBehSeen.assign(kDiffBehSize / 4, 0);
    for (size_t o = 0x60; o + 4 <= kDiffPawnSize; o += 4) m_diffPawnBase[o / 4] = Field<uint32_t>(p, o);
    for (size_t o = 0x60; beh && o + 4 <= kDiffBehSize; o += 4) m_diffBehBase[o / 4] = Field<uint32_t>(beh, o);
    Log("Probe: fielddiff " + eb.NameWithNumber(p) + " (" + eb.Name(eb.ClassOf(p)) + ", behavior " + (beh ? eb.Name(eb.ClassOf(beh)) : "none") +
        ", controller " + (eb.ControllerOf(p) ? std::string(eb.Name(eb.ClassOf(eb.ControllerOf(p)))) : std::string("none")) +
        "): snapshot taken; move it now, for " + std::to_string(static_cast<int>((m_diffUntilMs - now) / 1000.0)) + " s");
}

void Stage1Probe::FieldDiffTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    APawn* p = m_diffPawn;
    const bool gone = !p || eb.WorldEpoch() != m_diffEpoch || !eb.IsLiveObject(p) || eb.IsPendingKill(p);
    if (gone || now >= m_diffUntilMs) {
        if (!gone) {
            std::string ps, bs;
            int np = 0, nb = 0;
            for (size_t i = 0; i < m_diffPawnSeen.size(); ++i) if (m_diffPawnSeen[i]) { ++np; if (ps.size() < 900) { char t[12]; snprintf(t, sizeof t, " %zx", i * 4); ps += t; } }
            for (size_t i = 0; i < m_diffBehSeen.size(); ++i) if (m_diffBehSeen[i]) { ++nb; if (bs.size() < 900) { char t[12]; snprintf(t, sizeof t, " %zx", i * 4); bs += t; } }
            Log("Probe: fielddiff " + eb.NameWithNumber(p) + ": done; pawn words changed " + std::to_string(np) + " [" + ps + " ]; behavior words changed " +
                std::to_string(nb) + " [" + bs + " ]");
        } else Log("Probe: fielddiff: stopped (the pawn is gone)");
        m_diffUntilMs = 0;
        m_diffPawn = nullptr;
        return;
    }
    if (now < m_diffNextMs) return;
    m_diffNextMs = now + 500.0;
    auto scan = [&](UObject* obj, const char* what, size_t size, std::vector<uint32_t>& base, std::vector<uint8_t>& seen) {
        for (size_t o = 0x60; obj && o + 4 <= size; o += 4) {
            const uint32_t v = Field<uint32_t>(obj, o);
            if (v == base[o / 4] || seen[o / 4]) continue;
            seen[o / 4] = 1;
            if (m_diffLogs++ >= 150) continue;
            float f0, f1;
            memcpy(&f0, &base[o / 4], 4);
            memcpy(&f1, &v, 4);
            char line[160];
            snprintf(line, sizeof line, "Probe: fielddiff %s +0x%03zx: 0x%08x -> 0x%08x (int %d -> %d, float %.3g -> %.3g)", what, o, base[o / 4], v,
                     static_cast<int32_t>(base[o / 4]), static_cast<int32_t>(v), f0, f1);
            Log(line);
        }
    };
    scan(p, "pawn", kDiffPawnSize, m_diffPawnBase, m_diffPawnSeen);
    if (m_diffBeh && eb.IsLiveObject(m_diffBeh)) scan(m_diffBeh, "behavior", kDiffBehSize, m_diffBehBase, m_diffBehSeen);
}

// v0.19.106 (the user's 6 Nov decision: an outfit change shown at once; ME3's v0.18.75 outfitlive research probe for ME2). ME2's
// squad screen sets the outfit's plot int and the squadmate shows it from its next spawn: each outfit is its own BioH_<Name>_0N
// level. "outfitlive <tag|name> <value>": that level is loaded hidden next to the one the squadmate came from, and once in, its copy
// of the squadmate (by tag) lends its body/head/hair/headgear/visor/faceplate/helmet meshes and materials to ours (the level stays
// loaded so its package keeps them). "outfitlive status".
namespace {
struct OutfitPart { const char* label; size_t field; bool hench; };
const OutfitPart kOutfitParts[] = {
    { "body", Pawn_Mesh, false }, { "head", BioPawn_HeadMesh, false }, { "hair", BioPawn_HairMesh, false },
    { "headgear", BioPawn_HeadGearMesh, false }, { "visor", BioPawn_VisorMesh, false }, { "faceplate", BioPawn_FacePlateMesh, false },
    { "helmet", Henchman_HelmetMesh, true },
};
}

void Stage1Probe::OutfitLive(const std::string& args) {
    EngineBridge& eb = EngineBridge::Get();
    std::istringstream in(args);
    std::string who;
    int value = -1;
    in >> who >> value;
    if (Lower(who) == "status") {
        Log("Probe: outfitlive: " + std::string(m_outfitWaiting ? "waiting for " + m_outfitLevelName : "idle"));
        return;
    }
    APawn* p = FindPawn(who);
    if (!p || !eb.IsA(p, "BioPawn") || value < 0 || value > 9) { Log("Probe: outfitlive <tag|name> <outfit value 0-9> | status: no BioPawn '" + who + "' or no value"); return; }
    const std::string why = StartOutfitLive(p, value);
    if (!why.empty()) Log("Probe: outfitlive: " + why);
}

std::string Stage1Probe::StartOutfitLive(APawn* p, int value) {
    EngineBridge& eb = EngineBridge::Get();
    if (!p || !eb.IsLiveObject(p) || !eb.IsA(p, "BioPawn") || value < 0 || value > 9) return "no squadmate or no outfit value";
    if (m_outfitWaiting) return "another outfit is still loading";
    UObject* wi = eb.WorldInfo();
    if (!wi || !eb.PC()) return "no world";
    // the streaming level that holds our squadmate
    UObject* lvl = Field<UObject*>(p, Object_Outer);
    auto& levels = Field<TArray<UObject*>>(wi, WorldInfo_StreamingLevels);
    std::string fromName, list;
    const std::string tag = eb.FNameToString(eb.TagOf(p));
    for (int j = 0; levels.Data && j < std::min(levels.Count, 512); ++j) {
        UObject* ls = levels.Data[j];
        if (!ls) continue;
        const std::string n = eb.FNameToString(Field<FNameRaw>(ls, LevelStreaming_PackageName));
        if (lvl && Field<UObject*>(ls, LevelStreaming_LoadedLevel) == lvl) fromName = n;
    }
    // the variant: the last two digits of "BioH_<Name>_NN" replaced with the value's
    std::string want;
    if (fromName.size() > 3 && isdigit(static_cast<unsigned char>(fromName[fromName.size() - 1])) && isdigit(static_cast<unsigned char>(fromName[fromName.size() - 2]))) {
        char dd[4];
        snprintf(dd, sizeof dd, "%02d", value);
        want = fromName.substr(0, fromName.size() - 2) + dd;
    }
    const std::string stem = fromName.size() > 3 ? fromName.substr(0, fromName.size() - 2) : std::string();
    for (int j = 0; !stem.empty() && levels.Data && j < std::min(levels.Count, 512); ++j) {
        if (!levels.Data[j]) continue;
        const std::string n = eb.FNameToString(Field<FNameRaw>(levels.Data[j], LevelStreaming_PackageName));
        if (_strnicmp(n.c_str(), stem.c_str(), stem.size()) == 0)
            list += " " + n + (Field<UObject*>(levels.Data[j], LevelStreaming_LoadedLevel) ? "(loaded)" : "");
    }
    Log("Probe: outfitlive: " + eb.NameWithNumber(p) + " (tag " + tag + ") came from " + (fromName.empty() ? std::string("no streaming level") : fromName) +
        "; this world's levels like it:" + (list.empty() ? std::string(" none") : list));
    UObject* target = nullptr;
    for (int j = 0; !want.empty() && levels.Data && j < std::min(levels.Count, 512); ++j)
        if (levels.Data[j] && _stricmp(eb.FNameToString(Field<FNameRaw>(levels.Data[j], LevelStreaming_PackageName)).c_str(), want.c_str()) == 0) target = levels.Data[j];
    if (!target) return "no streaming level " + (want.empty() ? std::string("(no BioH_<Name>_NN pattern)") : want) + " in this world";
    if (lvl && Field<UObject*>(target, LevelStreaming_LoadedLevel) == lvl) {
        // v0.19.112: its own level; if an earlier swap changed its look, its own parts go back
        if (m_outfitOwnEpoch != eb.WorldEpoch()) { m_outfitOwn.clear(); m_outfitOwnEpoch = eb.WorldEpoch(); }
        auto it = m_outfitOwn.find(p);
        if (it == m_outfitOwn.end()) { Log("Probe: outfitlive: " + want + " is the one it already wears (its own look, never swapped)"); return ""; }
        int restored = 0;
        for (const SavedPart& sp : it->second) {
            if (!sp.comp || !eb.IsLiveObject(sp.comp)) continue;
            if (sp.mesh) { Parms::SetSkeletalMesh sm{ sp.mesh, 0u, 0u }; eb.Call(sp.comp, "SetSkeletalMesh", "SkeletalMeshComponent", &sm); }
            for (int m = 0; m < static_cast<int>(sp.mats.size()); ++m) {
                if (!sp.mats[m] || !eb.IsLiveObject(sp.mats[m])) continue;   // a runtime instance collected since: skipped
                Parms::SetMaterial sm2{ m, sp.mats[m] };
                eb.Call(sp.comp, "SetMaterial", "MeshComponent", &sm2);
            }
            Parms::SetHidden hdn{ sp.mesh ? 0u : 1u };
            eb.Call(sp.comp, "SetHidden", "PrimitiveComponent", &hdn);
            ++restored;
        }
        m_outfitOwn.erase(it);
        Log("Probe: outfitlive: " + eb.NameWithNumber(p) + " back to its own look from " + want + ": " + std::to_string(restored) + " parts put back");
        return "";
    }
    Parms::UpdateLevelStreaming u{ Field<FNameRaw>(target, LevelStreaming_PackageName), 1u, 0u, 0u };
    const bool ok = eb.Call(eb.PC(), "ClientUpdateLevelStreamingStatus", "PlayerController", &u);
    m_outfitWaiting = true;
    m_outfitSinceMs = EngineBridge::NowMs();
    m_outfitEpoch = eb.WorldEpoch();
    m_outfitLevel = target;
    m_outfitLevelName = want;
    m_outfitTarget = p;
    m_outfitTag = tag;
    Log("Probe: outfitlive: loading " + want + " hidden: " + (ok ? "OK" : "FAILED") + "; waiting for it");
    return ok ? "" : "the level load call failed";
}

void Stage1Probe::OutfitLiveTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (eb.WorldEpoch() != m_outfitEpoch) { m_outfitWaiting = false; Log("Probe: outfitlive: a new world; stopped"); return; }
    if (!eb.IsLiveObject(m_outfitLevel) || !eb.IsLiveObject(m_outfitTarget)) { m_outfitWaiting = false; Log("Probe: outfitlive: the level or the squadmate went away"); return; }
    UObject* loaded = Field<UObject*>(m_outfitLevel, LevelStreaming_LoadedLevel);
    if (!loaded) {
        if (now - m_outfitSinceMs > 20000.0) { m_outfitWaiting = false; Log("Probe: outfitlive: " + m_outfitLevelName + " didn't load in 20 s"); }
        return;
    }
    m_outfitWaiting = false;
    Log("Probe: outfitlive: " + m_outfitLevelName + " loaded (hidden) after " + std::to_string(static_cast<int>(now - m_outfitSinceMs)) + " ms");
    UObject* from = nullptr;
    std::string seen;
    TArray<UObject*>* objs = eb.GObjects();
    for (int32_t i = 0; objs && objs->Data && i < objs->Count && !from; ++i) {
        UObject* o = objs->Data[i];
        if (!o || eb.IsPendingKill(o) || Field<UObject*>(o, Object_Outer) != loaded || !eb.IsA(o, "BioPawn")) continue;
        const std::string tag = eb.FNameToString(eb.TagOf(static_cast<AActor*>(o)));
        if (seen.size() < 300) seen += " " + eb.NameWithNumber(o) + "[" + tag + "]";
        if (_stricmp(tag.c_str(), m_outfitTag.c_str()) == 0 && o != m_outfitTarget) from = o;
    }
    if (!from) { Log("Probe: outfitlive: no pawn tagged " + m_outfitTag + " in " + m_outfitLevelName + "; its pawns:" + (seen.empty() ? std::string(" none") : seen)); return; }
    std::string txt;
    const bool targetHench = eb.IsA(m_outfitTarget, "SFXPawn_Henchman"), fromHench = eb.IsA(from, "SFXPawn_Henchman");
    if (m_outfitOwnEpoch != eb.WorldEpoch()) { m_outfitOwn.clear(); m_outfitOwnEpoch = eb.WorldEpoch(); }
    if (!m_outfitOwn.count(m_outfitTarget)) {   // v0.19.112: its own look, before the first swap
        std::vector<SavedPart> own;
        for (const OutfitPart& part : kOutfitParts) {
            if (part.hench && !targetHench) continue;
            UObject* comp = Field<UObject*>(m_outfitTarget, part.field);
            if (!comp || !eb.IsLiveObject(comp)) continue;
            SavedPart sp;
            sp.comp = comp;
            sp.mesh = Field<UObject*>(comp, SkelMeshComp_SkeletalMesh);
            const auto& m = Field<TArray<UObject*>>(comp, MeshComp_Materials);
            for (int k = 0; m.Data && k < std::min(m.Count, 16); ++k) sp.mats.push_back(m.Data[k]);
            own.push_back(sp);
        }
        m_outfitOwn[m_outfitTarget] = own;
    }
    for (const OutfitPart& part : kOutfitParts) {
        if (part.hench && (!targetHench || !fromHench)) continue;
        UObject* ours = Field<UObject*>(m_outfitTarget, part.field);
        UObject* theirs = Field<UObject*>(from, part.field);
        if (ours && !eb.IsLiveObject(ours)) ours = nullptr;
        if (theirs && !eb.IsLiveObject(theirs)) theirs = nullptr;
        UObject* ourMesh = ours ? Field<UObject*>(ours, SkelMeshComp_SkeletalMesh) : nullptr;
        UObject* theirMesh = theirs ? Field<UObject*>(theirs, SkelMeshComp_SkeletalMesh) : nullptr;
        txt += std::string(txt.empty() ? "" : "; ") + part.label + " " + (ourMesh ? eb.Name(ourMesh) : "none") + " -> " + (theirMesh ? eb.Name(theirMesh) : "none");
        if (!ours) { txt += " (we have no component)"; continue; }
        if (!theirMesh) { Parms::SetHidden hdn{ 1u }; eb.Call(ours, "SetHidden", "PrimitiveComponent", &hdn); txt += " (ours hidden)"; continue; }
        {   // v0.19.108 (000891: _00 and _01 have the same meshes): the material names on both sides
            auto names = [&](UObject* comp) {
                std::string s;
                const auto& m = Field<TArray<UObject*>>(comp, MeshComp_Materials);
                for (int k = 0; m.Data && k < std::min(m.Count, 6); ++k) s += std::string(k ? ", " : "") + (m.Data[k] ? eb.Name(m.Data[k]) : "none");
                return "[" + s + "]";
            };
            txt += " materials " + names(ours) + " -> " + names(theirs);
        }
        Parms::SetSkeletalMesh sm{ theirMesh, 0u, 0u };
        const bool ok = eb.Call(ours, "SetSkeletalMesh", "SkeletalMeshComponent", &sm);
        const auto& mats = Field<TArray<UObject*>>(theirs, MeshComp_Materials);
        int n = 0;
        for (int m = 0; mats.Data && m < std::min(mats.Count, 16); ++m) {
            Parms::SetMaterial sm2{ m, mats.Data[m] };
            if (eb.Call(ours, "SetMaterial", "MeshComponent", &sm2)) ++n;
        }
        Parms::SetHidden hdn{ 0u };
        eb.Call(ours, "SetHidden", "PrimitiveComponent", &hdn);
        {   // v0.19.109 (000894: the body material differs, Jacob looked the same): what ours holds after the copy
            std::string after;
            const auto& m = Field<TArray<UObject*>>(ours, MeshComp_Materials);
            for (int k = 0; m.Data && k < std::min(m.Count, 6); ++k) after += std::string(k ? ", " : "") + (m.Data[k] ? eb.Name(m.Data[k]) : "none");
            txt += " (" + std::to_string(n) + " materials" + (ok ? "" : ", SetSkeletalMesh FAILED") + "; ours now [" + after + "])";
        }
    }
    Log("Probe: outfitlive: " + eb.NameWithNumber(m_outfitTarget) + " takes " + eb.NameWithNumber(from) + "'s look from " + m_outfitLevelName + ": " + txt +
        "; the level stays loaded (hidden). Screenshot it.");
}

// v0.21.272 (S4, me2-qa's n140): a client that is slow to load, as ME3's BodyProbe v0.21.69 has it: the game thread stops once at the next new world
static int s_slowLoadMs = 0;
static uint64_t s_slowLoadEpoch = 0;
static void SlowLoadTick() {
    if (s_slowLoadMs <= 0) return;
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.WorldInfo() || eb.WorldEpoch() == s_slowLoadEpoch) return;
    const int ms = s_slowLoadMs;
    s_slowLoadMs = 0;
    Log("Probe: slowload: the game thread stops for " + std::to_string(ms) + " ms at the new world (map '" + eb.MapName() + "')");
    Sleep(static_cast<DWORD>(ms));
    Log("Probe: slowload: the game thread runs again");
}
static void SlowLoadArm(const std::string& arg) {
    const int s = std::atoi(arg.c_str());
    s_slowLoadMs = s > 0 ? std::min(s, 20) * 1000 : 0;
    s_slowLoadEpoch = EngineBridge::Get().WorldEpoch();
    Log(s_slowLoadMs ? "Probe: slowload armed: " + std::to_string(s_slowLoadMs) + " ms at the next new world" : std::string("Probe: slowload off"));
}

void Stage1Probe::Tick() {
    SlowLoadTick();   // v0.21.272
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    if (m_shootStopMs > 0 && now < m_shootStopMs && eb.WorldEpoch() == m_shootEpoch) {   // v0.21.66: the fire key held
        if (UObject* pc = eb.PC()) Field<uint8_t>(pc, Controller_bFire) = 1;
        if (APawn* me = eb.PlayerPawn()) SampleShootAmmo(Field<UObject*>(me, Pawn_Weapon));   // v0.21.68
    }
    if (m_shootStopMs > 0 && (now >= m_shootStopMs || eb.WorldEpoch() != m_shootEpoch)) {   // v0.21.28: the shoot probe's StopFire
        m_shootStopMs = 0;
        if (UObject* pc = eb.PC(); pc && eb.WorldEpoch() == m_shootEpoch) {
            Field<uint8_t>(pc, Controller_bFire) = 0;   // v0.21.66: the fire key let go
            Parms::PCFireMode f{ 0 };
            Log(std::string("Probe: shoot: StopFire ") + (eb.Call(pc, "StopFire", "PlayerController", &f) ? "called" : "FAILED"));
            if (m_shootDirect && eb.IsLiveObject(m_shootDirect)) { Parms::PCFireMode wf{ 0 }; eb.Call(m_shootDirect, "StopFire", "Weapon", &wf); }   // v0.21.63
            m_shootDirect = nullptr;
            // v0.21.62: rounds used since StartFire (a reload in between shows as fewer)
            UObject* w = eb.PlayerPawn() ? Field<UObject*>(eb.PlayerPawn(), Pawn_Weapon) : nullptr;
            std::string used;
            if (w && w == m_shootWeapon && eb.IsLiveObject(w) && eb.IsA(w, "SFXWeapon")) {
                SampleShootAmmo(w);   // v0.21.68: the sum over reloads, never negative
                used = "; rounds used " + std::to_string(static_cast<int>(m_shootUsedSum + 0.5f)) +
                       (m_shootReloads ? " (" + std::to_string(m_shootReloads) + " reload(s) in between)" : std::string());
            }
            else if (w != m_shootWeapon)
                used = "; the weapon in hand changed";
            Log("Probe: shoot: our weapon now " + ShootWeaponState(w) + used);
        } else {
            Log("Probe: shoot: the world changed; no StopFire");
        }
    }
    if (m_faceUntilMs > 0) {   // v0.19.50: keep facing the target
        if (now >= m_faceUntilMs || eb.WorldEpoch() != m_faceEpoch || !FaceOnce(false)) {
            Log(std::string("Probe: face: ") + (now >= m_faceUntilMs ? "done" : "stopped (the target or our pawn is gone)"));
            m_faceUntilMs = 0;
            m_faceTarget = nullptr;
        }
    }
    if (UObject* w = eb.WorldInfo()) {
        if (m_noPause) {                       // v0.16.2: what a co-op host would do in LE2 (no SFXGRI.bPauseForCommand)
            uint32_t& f = Field<uint32_t>(w, WorldInfo_Flags7D8);
            const bool focus = eb.IsA(w, "BioWorldInfo") && (Field<uint32_t>(w, BioWorldInfo_FlagsB0C) & BioWorldInfo_bPausedByFocusLoss);
            if ((f & (WorldInfo_bPlayersOnly | WorldInfo_bPlayersOnlyPending)) || focus) {
                f &= ~(WorldInfo_bPlayersOnly | WorldInfo_bPlayersOnlyPending);
                if (focus) Field<uint32_t>(w, BioWorldInfo_FlagsB0C) &= ~BioWorldInfo_bPausedByFocusLoss;
                if (m_noPauseCleared++ % 300 == 0)
                    Log("Probe: nopause: cleared a pause (" + std::to_string(m_noPauseCleared) + " ticks so far; game mode " +
                        std::to_string(eb.CurrentGameMode()) + (focus ? ", focus loss" : "") + ")");
            }
        }
        if (m_clockUntilMs > 0 && now >= m_clockUntilMs) {
            m_clockUntilMs = 0;
            const float dg = Field<float>(w, WorldInfo_TimeSeconds) - m_clockGame0, dr = Field<float>(w, WorldInfo_RealTimeSeconds) - m_clockReal0;
            char b[160];
            snprintf(b, sizeof(b), "Probe: clock: game time advanced %.2f s in %.2f s real (%s); game mode %d", dg, dr,
                     dg < dr * 0.1f ? "PAUSED" : (dg < dr * 0.9f ? "slowed" : "running"), eb.CurrentGameMode());
            Log(b);
        }
    }
    if (m_castReapplyAtMs > 0 && now >= m_castReapplyAtMs) {
        UObject* pc = eb.PC();
        Parms::NoParms n{};
        const bool ok = pc && eb.Call(pc, "ApplyTacticalOrders", "BioPlayerController", &n);
        UObject* pw = (m_castPawn && !eb.IsPendingKill(m_castPawn)) ? PowerByName(m_castPawn, m_castPower, nullptr) : nullptr;
        ++m_castReapplies;
        Log("Probe: cast " + m_castPower + ": ApplyTacticalOrders again (" + std::to_string(m_castReapplies) + ") " + std::to_string(ok) +
            ", cooldown now " + (pw ? std::to_string(Field<float>(pw, Power_TimeUntilNextUse)) : std::string("?")));
        m_castReapplyAtMs = m_castReapplies < 2 ? now + 500.0 : 0;
    }
    if (m_castCheckAtMs > 0 && now >= m_castCheckAtMs) {
        m_castCheckAtMs = 0;
        UObject* pw = (m_castPawn && !eb.IsPendingKill(m_castPawn)) ? PowerByName(m_castPawn, m_castPower, nullptr) : nullptr;
        Log("Probe: cast " + m_castPower + ": 1.5 s later cooldown " + (pw ? std::to_string(Field<float>(pw, Power_TimeUntilNextUse)) : std::string("?")) +
            " (> 0 means the power fired)");
    }
    if (m_replyCheckAtMs > 0 && now >= m_replyCheckAtMs) { m_replyCheckAtMs = 0; ConvInfo(); }   // v0.16.8
    ReactWatchTick(now);   // v0.19.11
    if (m_animUntilMs > 0) AnimWatchTick(now);   // v0.19.96
    if (m_hammerUntilMs > 0) HammerWatchTick(now);   // v0.19.114
    if (m_shepUntilMs > 0) ShepBodyTick(now);        // v0.21.119
    if (m_galaxyUntilMs > 0) GalaxyTick(now);        // v0.19.149
    if (m_stickUntilMs > 0) GalaxyStickTick(now);    // v0.21.130
    if (!m_landEvents.empty()) LandWatchTick();      // v0.19.155
    if (m_heavyWatchUntilMs > 0) HeavyWatchTick(now);   // v0.19.141
    if (m_petUntilMs > 0) PetWatchTick(now);   // v0.19.116
    if (m_diffUntilMs > 0) FieldDiffTick(now);   // v0.19.101
    if (!m_keptLevels.empty() && now - m_keptCheckMs > 1000.0) {   // v0.21.30: `streaming show <level> keep`
        m_keptCheckMs = now;
        if (eb.WorldEpoch() != m_keptEpoch) {
            Log("Probe: streaming: a new world; " + std::to_string(m_keptLevels.size()) + " kept level(s) let go");
            m_keptLevels.clear();
        }
        for (KeptLevel& k : m_keptLevels) {
            if (!eb.IsLiveObject(k.ls) || !eb.PC()) continue;
            const uint32_t fl = Field<uint32_t>(k.ls, LevelStreaming_Flags);
            if ((fl & LevelStreaming_bIsVisible) && (fl & LevelStreaming_bShouldBeVisible)) continue;
            if (fl & LevelStreaming_bHasLoadRequestPending) continue;
            Parms::UpdateLevelStreaming u{ Field<FNameRaw>(k.ls, LevelStreaming_PackageName), 1u, 1u, 0u };
            const bool ok = eb.Call(eb.PC(), "ClientUpdateLevelStreamingStatus", "PlayerController", &u);
            if (++k.reshown <= 5 || k.reshown % 30 == 0)
                Log("Probe: streaming: " + k.name + " was set hidden again (the level's own streaming); kept: shown again " + (ok ? "(asked)" : "(FAILED)") +
                    " [" + std::to_string(k.reshown) + "]");
        }
    }
    if (m_streamWait) {   // v0.21.28: `streaming show|hide|load` reached its state?
        if (eb.WorldEpoch() != m_streamWaitEpoch || !eb.IsLiveObject(m_streamWait)) {
            Log("Probe: streaming: " + m_streamWaitName + ": the world changed before it got there");
            m_streamWait = nullptr;
        } else {
            const bool loaded = Field<UObject*>(m_streamWait, LevelStreaming_LoadedLevel) != nullptr;
            const bool visible = (Field<uint32_t>(m_streamWait, LevelStreaming_Flags) & LevelStreaming_bIsVisible) != 0;
            const char* state = m_streamWaitShow ? (visible ? "visible" : nullptr) : (loaded && !visible ? "loaded and hidden" : nullptr);
            if (state) { Log("Probe: streaming: " + m_streamWaitName + " is " + state); m_streamWait = nullptr; }
            else if (now > m_streamWaitUntilMs) {
                Log("Probe: streaming: " + m_streamWaitName + " didn't get there in 60 s (" + (loaded ? "loaded" : "not loaded") + (visible ? ", visible" : ", hidden") + ")");
                m_streamWait = nullptr;
            }
        }
    }
    if (m_outfitWaiting) OutfitLiveTick(now);   // v0.19.106
    InvulnerableTick(now);   // v0.19.47
    FragileTick();   // v0.21.224: after it, so this one wins
    if (m_doorCheckAtMs > 0 && now >= m_doorCheckAtMs) {
        m_doorCheckAtMs = 0;
        if (m_doorCheck && eb.WorldEpoch() == m_doorCheckEpoch && !eb.IsPendingKill(m_doorCheck))
            Log("Probe: door " + eb.NameWithNumber(m_doorCheck) + ": 2 s later state " + std::to_string(Field<uint8_t>(m_doorCheck, Door_CurrentDoorState)) +
                " (0 Closed, 1 Open, 2 Hackable, 3 PlotLocked, 4 Disabled)");
    }
    OpsOffTick(now);   // v0.21.104
    if (m_kismetWatch) {
        if (eb.WorldEpoch() != m_kismetEpoch) { m_kismetEpoch = eb.WorldEpoch(); m_usedEvents.clear(); m_kismetScanAtMs = now + 3000.0; }
        else if (now >= m_kismetScanAtMs && eb.WorldSettled()) { m_kismetScanAtMs = now + 5000.0; KismetScan(); }
        KismetPoll();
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
    if (m_openUntilMs > 0) {   // v0.21.97: open <map> settles when a new world has a player pawn
        if (eb.WorldEpoch() != m_openEpoch && eb.PlayerPawn()) {
            m_openUntilMs = 0;
            APawn* pawn = eb.PlayerPawn();
            Log("Probe: open " + m_openMap + ": the world is now " + eb.MapName() + " (player pawn " + eb.Name(eb.ClassOf(pawn)) +
                (eb.InMission() ? ", a mission" : "") + ", game mode " + ModeName(eb.CurrentGameMode()) + ")");
            if (!m_openDir.empty()) {
                const std::string ch = FolderChanges(m_openDir, m_openBefore);
                Log("Probe: open " + m_openMap + ": career " + m_openCareer + " files changed so far:" + (ch.empty() ? " none" : ch));
                m_openCompareAtMs = now + 30000.0;
            }
        } else if (now >= m_openUntilMs) {
            m_openUntilMs = 0;
            Log("Probe: open " + m_openMap + ": " + (eb.WorldEpoch() == m_openEpoch ? "no new world" : "a new world (map " + eb.MapName() + ") but no player pawn") +
                " 60 s later");
        }
    }
    if (m_saveCheckAtMs > 0 && now >= m_saveCheckAtMs) SaveNewCheck();
    if (m_openCompareAtMs > 0 && now >= m_openCompareAtMs) {   // v0.21.98
        m_openCompareAtMs = 0;
        const std::string ch = FolderChanges(m_openDir, m_openBefore);
        Log("Probe: open " + m_openMap + ": career " + m_openCareer + " files changed since the open, 30 s after it settled:" +
            (ch.empty() ? " none" : ch));
    }
    if (m_loadCheckAtMs > 0 && now >= m_loadCheckAtMs) {
        m_loadCheckAtMs = 0;
        Log("Probe: loadsave " + m_loadCheckFile + ": " + (eb.WorldEpoch() == m_loadCheckEpoch ? "no new world 20 s later (ignored?)"
                                                                                              : "a new world started (map " + eb.MapName() + ")"));
    }
    UObject* wi = eb.WorldInfo();
    if (m_pauseWatch && wi) {
        const uint32_t f = Field<uint32_t>(wi, WorldInfo_Flags7D8);
        const bool bioWi = eb.IsA(wi, "BioWorldInfo");
        const int state = ((f & WorldInfo_bPlayersOnly) ? 1 : 0) | ((f & WorldInfo_bPlayersOnlyPending) ? 2 : 0) |
                          ((bioWi && (Field<uint32_t>(wi, BioWorldInfo_FlagsB0C) & BioWorldInfo_bPausedByFocusLoss)) ? 4 : 0) |
                          (Field<UObject*>(wi, WorldInfo_Pauser) ? 8 : 0);
        if (state != m_lastPause) {
            const int m = eb.CurrentGameMode();
            Log(std::string("Probe: pausewatch: bPlayersOnly ") + ((state & 1) ? "1" : "0") + ", pending " + ((state & 2) ? "1" : "0") +
                ", pausedByFocusLoss " + ((state & 4) ? "1" : "0") + ", Pauser " + ((state & 8) ? "set" : "none") + "; game mode " +
                std::to_string(m) + " (" + ModeName(m) + ")");
            m_lastPause = state;
        }
    }
    if (m_convWatch && wi && eb.IsA(wi, "BioWorldInfo")) {
        UObject* conv = Field<UObject*>(wi, BioWorldInfo_CurrentConversation);
        const int32_t e = conv ? Field<int32_t>(conv, Conversation_CurrentEntry) : -99;
        const int32_t s = conv ? Field<int32_t>(conv, Conversation_SelectedReply) : -99;
        const int32_t r = conv ? Field<int32_t>(conv, Conversation_CurrentReply) : -99;
        const uint32_t i = conv ? Field<uint32_t>(conv, Conversation_InterruptInfo + 0x0C) : 0;
        if (conv != m_lastConv || e != m_lastEntry || s != m_lastSelected || r != m_lastReply || i != m_lastInterruptFlags) {
            if (conv) ConvInfo();
            else Log("Probe: convwatch: conversation ended (m_oCurrentConversation None)");
            m_lastConv = conv; m_lastEntry = e; m_lastSelected = s; m_lastReply = r; m_lastInterruptFlags = i;
        }
    }
}

} // namespace ME3Coop
