// v0.20.115 (the user's galaxy-map line request, 11 Nov ~16:25). See GalaxyLE1.hpp.
// Dump references (E:\ME LE 1 Dump): SFXGame.txt BioCameraBehaviorGalaxy #10253-#10325 (its Tick is native: the map's state lives
// in its fields), BioSFHandler_GalaxyMap #20667-#20691 (m_bInPlanetPanel), SFXGameModeGalaxy #26556 (GalaxyCam);
// BIOG_2DA_UNC_GalaxyMap_X.txt (GalaxyMap_Cluster/System/Planet tables, columns Label, Name, System, Cluster).
// Which camera field names the selected row is not in the dump: `galaxy info` logs every candidate, Read() uses the ones the
// first Runt run confirms (until then it fills the names from m_nActiveWorld / m_nHighlightWorld as planet rows).
#include "GalaxyLE1.hpp"

#include <cstdio>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "Core/Log.hpp"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include "GameState.hpp"
#include "EngineBridge.hpp"
#include "Network/NetManager.hpp"
#include "PortHelm.hpp"
#include "PortKismet.hpp"
#include "PortSave.hpp"
#include "Util/Validation.hpp"
#include "Network/PacketDefs.hpp"
#include "PortGame.hpp"
#include "SdkLayout.hpp"

namespace ME3Coop {
namespace GalaxyLE1 {

using namespace Sdk;

namespace {

std::string Hex(uint64_t v) { char b[24]; snprintf(b, sizeof b, "0x%llX", static_cast<unsigned long long>(v)); return b; }

UObject* GalaxyCam() {
    EngineBridge& eb = EngineBridge::Get();
    if (eb.CurrentGameMode() != GameMode_Galaxy) return nullptr;
    UObject* pc = eb.PC();
    UObject* mgr = (pc && eb.IsA(pc, "BioPlayerController")) ? Field<UObject*>(pc, BioPC_GameModeManager) : nullptr;
    if (!mgr || !eb.IsLiveObject(mgr)) return nullptr;
    auto& modes = Field<TArray<UObject*>>(mgr, GameModeManager_GameModes);
    UObject* mode = (modes.Data && modes.Count > GameMode_Galaxy) ? modes.Data[GameMode_Galaxy] : nullptr;
    if (!mode || !eb.IsLiveObject(mode) || !eb.IsA(mode, "SFXGameModeGalaxy")) return nullptr;
    UObject* cam = Field<UObject*>(mode, GameModeGalaxy_GalaxyCam);
    return (cam && eb.IsLiveObject(cam) && eb.IsA(cam, "BioCameraBehaviorGalaxy")) ? cam : nullptr;
}

// The live BioSFHandler_GalaxyMap (a GObjects scan, then its slot is kept and re-checked).
UObject* s_handler = nullptr;
int32_t s_handlerIndex = -1;
double s_handlerScanMs = 0;
UObject* Handler() {
    EngineBridge& eb = EngineBridge::Get();
    if (s_handler && eb.IsLiveAt(s_handler, s_handlerIndex) && !eb.IsPendingKill(s_handler)) return s_handler;
    s_handler = nullptr;
    const double now = EngineBridge::NowMs();
    if (now - s_handlerScanMs < 2000.0) return nullptr;   // at most one scan every 2 s
    s_handlerScanMs = now;
    UClass* cls = eb.FindClass("BioSFHandler_GalaxyMap");
    TArray<UObject*>* objs = eb.GObjects();
    if (!cls || !objs || !objs->Data) return nullptr;
    for (int32_t i = 0; i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || eb.ClassOf(o) != cls) continue;
        if (eb.NameWithNumber(o).rfind("Default__", 0) == 0) continue;
        s_handler = o; s_handlerIndex = i;
        return o;
    }
    return nullptr;
}

bool ColumnName(const char* column, FNameRaw& out) {
    static std::map<std::string, FNameRaw> s_names;
    auto it = s_names.find(column);
    if (it != s_names.end()) { out = it->second; return out.Index != 0 || out.Number != 0; }
    FNameRaw n{};
    const bool ok = EngineBridge::Get().FindName(column, n);
    s_names[column] = ok ? n : FNameRaw{};
    out = n;
    return ok;
}

bool IntCell(UObject* table, int row, const char* column, int& out) {
    EngineBridge& eb = EngineBridge::Get();
    if (!table || !eb.IsLiveObject(table) || !eb.IsA(table, "Bio2DA")) return false;
    Parms::Bio2DAIntNumN p{};
    p.nRowID = row;
    if (!ColumnName(column, p.sColumn)) return false;
    if (!eb.Call(table, "GetIntEntryNumN", "Bio2DA", &p) || !p.ReturnValue) return false;
    out = p.nEntry;
    return true;
}

// the engine allocates each returned string (never freed here): cached, one call per table, row and column
std::string StringCell(UObject* table, int row, const char* column, bool cache = true) {
    static std::map<std::string, std::string> s_cache;
    EngineBridge& eb = EngineBridge::Get();
    if (!table || !eb.IsLiveObject(table) || !eb.IsA(table, "Bio2DA")) return {};
    const std::string key = eb.NameWithNumber(table) + "|" + std::to_string(row) + "|" + column;
    auto it = s_cache.find(key);
    if (it != s_cache.end()) return it->second;
    Parms::Bio2DAStringNumN p{};
    p.nRowID = row;
    std::string out;
    if (ColumnName(column, p.sColumn) && eb.Call(table, "GetStringEntryNumN", "Bio2DA", &p) && p.ReturnValue &&
        p.sEntry.Count > 0 && p.sEntry.Count <= 256 && p.sEntry.Data) out = EngineBridge::FStringToUtf8(p.sEntry);
    if (cache && s_cache.size() < 1024) s_cache[key] = out;
    return out;
}

std::string StrRef(int32_t id) {
    static std::map<int32_t, std::string> s_cache;   // the engine strings aren't freed: one call per strref
    if (id <= 0) return {};
    auto it = s_cache.find(id);
    if (it != s_cache.end()) return it->second;
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    UObject* game = wi ? Field<UObject*>(wi, WorldInfo_Game) : nullptr;
    std::string out;
    Parms::GetSimpleString p{ id, 0, { nullptr, 0, 0 } };
    if (game && eb.IsA(game, "BioSPGame") && eb.Call(game, "GetSimpleString", "BioSPGame", &p)) out = EngineBridge::FStringToUtf8(p.ReturnValue);
    if (s_cache.size() < 1024) s_cache[id] = out;
    return out;
}

// A row's display name: its Name strref's text, else its Label.
std::string RowName(UObject* table, int row) {
    if (row <= 0) return {};
    int ref = 0;
    if (IntCell(table, row, "Name", ref) && ref > 0) {
        const std::string t = StrRef(ref);
        if (!t.empty()) return t;
    }
    return StringCell(table, row, "Label");
}

std::string ActorLine(UObject* a) {
    EngineBridge& eb = EngineBridge::Get();
    if (!a) return "none";
    if (!eb.IsLiveObject(a)) return "(not live) " + Hex(reinterpret_cast<uintptr_t>(a));
    std::string s = eb.NameWithNumber(a) + " [" + eb.NameWithNumber(reinterpret_cast<UObject*>(eb.ClassOf(a))) + "]";
    if (eb.IsA(a, "Actor")) s += " tag " + eb.FNameToString(eb.TagOf(static_cast<AActor*>(a)));
    return s;
}

// v0.20.116 (E115-1, 001110): the selected actors' tags are row labels ("Cluster07", "System01"). System labels repeat in
// every cluster (System01 is Widow, Sol, Utopia, Pax...), so a system is found by its label and its cluster, a planet by its
// label and its system. Each table's rows are indexed once (label, the parent column), while its object lives.
struct Row { int id = 0; std::string label; int parent = 0; };
struct Index { UObject* table = nullptr; int32_t slot = -1; std::vector<Row> rows; std::string how; };
Index s_index[3];   // 0 clusters, 1 systems, 2 planets

int32_t SlotOf(UObject* o) {
    TArray<UObject*>* objs = EngineBridge::Get().GObjects();
    if (!o || !objs || !objs->Data) return -1;
    const int32_t i = Field<int32_t>(o, Object_Index);
    return (i >= 0 && i < objs->Count && objs->Data[i] == o) ? i : -1;
}

const Index& IndexOf(int which, UObject* table) {
    EngineBridge& eb = EngineBridge::Get();
    Index& x = s_index[which];
    if (x.table == table && table && eb.IsLiveAt(table, x.slot)) return x;
    x = Index{};
    if (!table || !eb.IsLiveObject(table) || !eb.IsA(table, "Bio2DA")) return x;
    x.table = table; x.slot = SlotOf(table);
    const char* parentColumn = which == 1 ? "Cluster" : which == 2 ? "System" : nullptr;
    std::vector<int> ids;
    if (eb.IsA(table, "Bio2DANumberedRows")) {
        auto& nums = Field<TArray<int32_t>>(table, Bio2DANumbered_RowNumbers);
        if (nums.Data && nums.Count > 0 && nums.Count <= 5000) ids.assign(nums.Data, nums.Data + nums.Count);
    }
    x.how = ids.empty() ? "rows 1-2100 scanned" : std::to_string(ids.size()) + " row numbers";
    if (ids.empty()) for (int r = 1; r <= 2100; ++r) ids.push_back(r);
    for (int id : ids) {
        Row row; row.id = id;
        row.label = StringCell(table, id, "Label", false);
        if (row.label.empty()) continue;
        if (parentColumn) IntCell(table, id, parentColumn, row.parent);
        x.rows.push_back(row);
    }
    return x;
}

// the row with this label (case-insensitive) whose parent column is the parent's row id (v0.20.118, E117-1: system 8 Utopia
// has Cluster=6, Exodus's row; matching the label's number too took planet row 2, *Placeholder*, for Arcadia)
int FindRow(int which, UObject* table, const std::string& label, int parentRow) {
    if (label.empty()) return 0;
    int any = 0, hits = 0;
    for (const Row& r : IndexOf(which, table).rows) {
        if (_stricmp(r.label.c_str(), label.c_str()) != 0) continue;
        if (which == 0 || (parentRow > 0 && r.parent == parentRow)) return r.id;
        any = r.id; ++hits;
    }
    return (hits == 1) ? any : 0;   // a unique label needs no parent
}

std::string TagOfActor(UObject* a) {
    EngineBridge& eb = EngineBridge::Get();
    if (!a || !eb.IsLiveObject(a) || !eb.IsA(a, "Actor")) return {};
    return eb.FNameToString(eb.TagOf(static_cast<AActor*>(a)));
}

char Label2[16];
std::string Numbered(const char* prefix, int n) { snprintf(Label2, sizeof Label2, "%s%02d", prefix, n); return Label2; }

std::string LowerG(std::string s) { for (char& c : s) c = static_cast<char>(tolower(static_cast<unsigned char>(c))); return s; }

// v0.20.119: a plot int straight from the table (as PortPlot reads it)
bool PlotInt(int index, int32_t& out) {
    UObject* t = PortGame::PlotTable();
    if (!t || index < 0) return false;
    auto& ints = Field<TArray<int32_t>>(t, GlobalVars_IntVariables);
    if (!ints.Data || index >= ints.Count || ints.Count > 100000) return false;
    out = ints.Data[index];
    return true;
}

// SequenceObject.m_aObjComment's first line ("CloseMap", "Yunthorl - L01"), "" if none
std::string ObjComment(UObject* op) {
    auto& c = Field<TArray<FStringRaw>>(op, SeqObj_ObjComment);
    if (!c.Data || c.Count <= 0 || c.Count > 16) return {};
    const FStringRaw& s = c.Data[0];
    return (s.Data && s.Count > 0 && s.Count <= 200) ? EngineBridge::FStringToUtf8(s) : std::string();
}

} // namespace

Where Read() {
    Where w;
    UObject* cam = GalaxyCam();
    if (!cam) return w;
    w.open = true;
    w.state = Field<int32_t>(cam, GalaxyCam_CurrentState);
    if (UObject* h = Handler()) w.planetPanel = (Field<uint32_t>(h, GalaxyHandler_Flags) & 0x4) != 0;   // m_bInPlanetPanel
    UObject* clusters = Field<UObject*>(cam, GalaxyCam_ClusterTable);
    UObject* systems = Field<UObject*>(cam, GalaxyCam_SystemTable);
    UObject* planets = Field<UObject*>(cam, GalaxyCam_PlanetTable);
    // The ship's place (m_nActiveWorld = plot int 105: cluster * 10000 + system * 100 + planet, 70200 in 001110 and on 8 Nov)
    // fills what the camera has no actor for.
    const int aw = Field<int32_t>(cam, GalaxyCam_ActiveWorld);
    std::string cl = TagOfActor(Field<UObject*>(cam, GalaxyCam_SelectedCluster));
    std::string sy = TagOfActor(Field<UObject*>(cam, GalaxyCam_SelectedSystem));
    std::string pl = TagOfActor(Field<UObject*>(cam, GalaxyCam_SelectedPlanet));
    if (cl.empty() && aw >= 10000) cl = Numbered("Cluster", aw / 10000);
    const int cRow = FindRow(0, clusters, cl, 0);
    if (cRow > 0) w.cluster = RowName(clusters, cRow);
    if (!sy.empty() && w.state >= 3) {   // a system of the cluster on screen (state 3 and up: inside it)
        const int sRow = FindRow(1, systems, sy, cRow);
        if (sRow > 0) w.system = RowName(systems, sRow);
        if (!pl.empty() && sRow > 0 && w.state >= 4) {   // state 4: the planet's panel (E115-1, 001117)
            const int pRow = FindRow(2, planets, pl, sRow);
            if (pRow > 0) w.planet = RowName(planets, pRow);
        }
    }
    return w;
}

std::atomic<uint32_t> g_travelConfirmName{ 0xFFFFFFFFu };

// v0.20.123 (R5-2, 001159: the selection follows the cursor, not the camera's fields): `galaxy nudge stick|cursor <x> <y> <ms>`
// writes the screen's left stick (or cursor delta) every tick for <ms>, as a pad or a mouse would; `galaxy planetmap <n>` writes
// the camera's m_nPlanetMap (does a landing read it? then the host can land without a selection).
namespace {
int s_nudgeMode = 0;   // 1 stick, 2 cursor
float s_nudgeX = 0, s_nudgeY = 0;
double s_nudgeUntilMs = 0;
}

// v0.20.124 (R5-2, 001161: the stick moves a crosshair over the system and the hover selects): `galaxy seek <tag>` steers the
// stick to a drawn object. It calibrates the stick's two axes (150 ms each), then each tick solves for the stick that moves the
// crosshair toward the target (least squares over the two measured moves), until the selection's tag is the target's (10 s cap).
namespace {
int s_seekPhase = 0;          // 0 off, 1 calibrating X, 2 calibrating Y, 3 steering
std::string s_seekTag;
UObject* s_seekTarget = nullptr;
double s_seekPhaseMs = 0, s_seekStartMs = 0;
FVector s_seekFrom, s_seekD1, s_seekD2;
int s_seekTicks = 0;

FVector Sub(const FVector& a, const FVector& b) { return FVector(a.X - b.X, a.Y - b.Y, a.Z - b.Z); }
double Dot(const FVector& a, const FVector& b) { return double(a.X) * b.X + double(a.Y) * b.Y + double(a.Z) * b.Z; }

void SeekStop(UObject* h, const std::string& why) {
    if (h) { Field<float>(h, GalaxyHandler_LeftStickX) = 0; Field<float>(h, GalaxyHandler_LeftStickY) = 0; }
    UObject* cam = GalaxyCam();
    Log("GalaxyProbe: seek " + s_seekTag + ": " + why + " after " + std::to_string(static_cast<int>(EngineBridge::NowMs() - s_seekStartMs)) +
        " ms, " + std::to_string(s_seekTicks) + " ticks; selected object " + TagOfActor(cam ? Field<UObject*>(cam, GalaxyCam_SelectedObject) : nullptr));
    s_seekPhase = 0; s_seekTarget = nullptr;
}

void SeekTick() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* cam = GalaxyCam();
    UObject* h = cam ? Handler() : nullptr;
    const double now = EngineBridge::NowMs();
    if (!cam || !h) { SeekStop(h, "the map closed"); return; }
    UObject* cross = Field<UObject*>(cam, GalaxyCam_CrossHairObject);
    if (!cross || !eb.IsLiveObject(cross) || !s_seekTarget || !eb.IsLiveObject(s_seekTarget)) { SeekStop(h, "no crosshair or target actor"); return; }
    ++s_seekTicks;
    const FVector at = eb.Location(static_cast<AActor*>(cross));
    if (s_seekPhase == 1 || s_seekPhase == 2) {
        if (now - s_seekPhaseMs < 150.0) {
            Field<float>(h, GalaxyHandler_LeftStickX) = s_seekPhase == 1 ? 1.0f : 0.0f;
            Field<float>(h, GalaxyHandler_LeftStickY) = s_seekPhase == 2 ? 1.0f : 0.0f;
            return;
        }
        (s_seekPhase == 1 ? s_seekD1 : s_seekD2) = Sub(at, s_seekFrom);
        s_seekFrom = at; s_seekPhaseMs = now; ++s_seekPhase;
        if (s_seekPhase == 3) {
            char b[200];
            snprintf(b, sizeof b, "calibrated: stick X moves (%.0f, %.0f, %.0f), Y (%.0f, %.0f, %.0f) per 150 ms",
                     s_seekD1.X, s_seekD1.Y, s_seekD1.Z, s_seekD2.X, s_seekD2.Y, s_seekD2.Z);
            Log("GalaxyProbe: seek " + s_seekTag + ": " + b);
        }
        return;
    }
    if (TagOfActor(Field<UObject*>(cam, GalaxyCam_SelectedObject)) == s_seekTag) { SeekStop(h, "selected"); return; }
    if (now - s_seekStartMs > 10000.0) { SeekStop(h, "timed out"); return; }
    const FVector e = Sub(eb.Location(static_cast<AActor*>(s_seekTarget)), at);
    const double a11 = Dot(s_seekD1, s_seekD1), a12 = Dot(s_seekD1, s_seekD2), a22 = Dot(s_seekD2, s_seekD2);
    const double det = a11 * a22 - a12 * a12;
    if (std::fabs(det) < 1e-6) { SeekStop(h, "the stick's two moves are parallel (no calibration)"); return; }
    const double b1 = Dot(s_seekD1, e), b2 = Dot(s_seekD2, e);
    double sx = (b1 * a22 - b2 * a12) / det, sy = (a11 * b2 - a12 * b1) / det;
    const double m = std::max(std::fabs(sx), std::fabs(sy));
    if (m > 1.0) { sx /= m; sy /= m; }
    Field<float>(h, GalaxyHandler_LeftStickX) = static_cast<float>(sx);
    Field<float>(h, GalaxyHandler_LeftStickY) = static_cast<float>(sy);
    if (s_seekTicks % 30 == 0) {
        char b[160];
        snprintf(b, sizeof b, "steering: off by (%.0f, %.0f, %.0f), stick (%.2f, %.2f)", e.X, e.Y, e.Z, sx, sy);
        Log("GalaxyProbe: seek " + s_seekTag + ": " + b);
    }
}
} // namespace

// ---- v0.20.125: a client pilot's travel and surveys through the host ----------------------------------------------------
std::atomic<void*> g_evtClass{ nullptr }, g_pmClass{ nullptr }, g_areaClass{ nullptr };
std::atomic<void*> g_msgClass{ nullptr };   // v0.21.143 (H3)

// v0.21.41 (the automatic landing): Probe is GalaxyLE1.hpp's
void PostKey(int vk, int holdMs);     // v0.21.41: below (v0.21.40's `galaxy key` machinery)
namespace {
bool s_netRegistered = false;
// v0.20.128 (the user's choice 12 Nov, option 1): a pilot's landing asks the host; on yes the host lands from its own map
std::string s_landAskName;          // client: the planet of our last land request (for the answer's line)
std::string s_hostLandName;         // host: the landing we accepted, until we land or 3 minutes pass
uint8_t s_hostLandSlot = 0;
double s_hostLandUntilMs = 0;
bool s_hostLandShown = false;       // host: the reminder shown on our own map
int32_t s_hostLandMap = 0;          // v0.21.41: the requested planet's Map id (the pilot's panel's PlanetMap)
int s_autoPhase = 0;                // v0.21.41 (H4 (a)): 0 off, 1 wait for the helm, 2 our map opening, 3 to the planet, 4 the panel, 5 landing
double s_autoPhaseMs = 0, s_autoStepMs = 0;
int s_autoTries = 0;
// v0.21.235 (me1-qa 002812, Edolus: the game's first-visit talk (GalaxyMap.TransitionEvents BioSeqAct_StartConversation_4) closed the
// host's map between the planet's selection and its Land, and the map came back by itself 5 s later on Edolus's panel): a map that
// closes during steps 3-4 is waited for (30 s), and opened again once if it stays shut after the talk; only then the landing stops
double s_autoGoneMs = 0;             // when our map went away in step 3/4 (0 = it's open)
int s_autoReopens = 0;
int s_closeLeft = 0;                // v0.21.44 (me1-qa 001518: one Escape only backed out to the system view, so the helm stayed held):
double s_closeNextMs = 0;           // client: after the host's yes to our Land, Escapes posted until our map is closed
double s_closeUntilMs = 0, s_closeSentMs = 0;   // v0.21.46 (001521: six Escapes on a timer stopped at the galaxy view, two of them lost
int s_closeState = -1;                          // while the camera moved): one Escape per state change (2.5 s at most each), up to 20 s
uint8_t s_requestId = 0;
// v0.21.124 (H5, DECISIONS b40fbc57: "cover both screens; clients get a large 'Closing map' box and the host gets 'Autoland in
// progress', until the landing finishes or fails"): the host's cover follows s_autoPhase; the asking client's goes up with the host's
// yes and lifts at the next world, at the host's Failed (sent when its automatic landing gives up) or after 3 minutes
GalaxyActionPacket s_hostLandReq{};  // host: the accepted landing request (its Failed answer when the automatic landing gives up)
bool s_hostCover = false, s_clientCover = false;
double s_clientCoverUntilMs = 0;
uint64_t s_clientCoverEpoch = 0;
// client pilot: the ship's place last sent (or found when we got the helm), and when our ints last changed
int32_t s_sentI13 = 0, s_sentI45 = 0, s_sentI105 = 0;
int32_t s_seenI13 = 0, s_seenI45 = 0, s_seenI105 = 0;
double s_seenMs = 0;
bool s_pilotSeen = false;
int s_netLogs = 0;
void NetLog(const std::string& s) { if (s_netLogs < 200 && ++s_netLogs) Log("GalaxyLE1: " + s); }

bool UnderPlanetEvents(UObject* op) {
    const std::string path = LowerG(EngineBridge::Get().FullPath(op, 12));
    return path.find("galaxymap.planetactivationevents") != std::string::npos;
}

// v0.21.143 (the 25 Nov session's H3: "P2 doesn't see the survey results P3 triggers"; DECISIONS 324106cf): a survey's result is
// a BioSeqAct_ShowMessage at the end of its planet event's chain (BIOA_NOR10_03_DSG Mineral_Surveys: GalaxyMap event, PMCheckState,
// PMExecuteTransition, ShowMessage). Only the pilot's game and the host's run it, so the host sends each one it runs (GalaxyNotice,
// 515) and the other clients show it as a notice; the pilot, whose own box showed it, skips the copy.
namespace {
int s_noticeSlot = 0;              // the player whose survey the host fired last (0 = its own), for the notice's "<who> surveyed"
double s_noticeSlotMs = -1e12;
int s_ownMsgRef = 0;               // client: the last planet-event message our own game showed, and when
double s_ownMsgMs = -1e12;

std::string SimpleString(int32_t id) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    UObject* game = wi ? Field<UObject*>(wi, WorldInfo_Game) : nullptr;
    Parms::GetSimpleString p{ id, 0, { nullptr, 0, 0 } };
    if (id > 0 && game && eb.IsA(game, "BioSPGame") && eb.Call(game, "GetSimpleString", "BioSPGame", &p)) return EngineBridge::FStringToUtf8(p.ReturnValue);
    return std::string();
}

void HostSendMessage(UObject* o) {
    const int32_t ref = Field<int32_t>(o, ShowMessage_SrText);
    GalaxyNoticePacket p{};
    p.kind = GalaxyNoticeKind::Message;
    p.strRef = ref;
    p.slot = static_cast<uint8_t>(EngineBridge::NowMs() - s_noticeSlotMs < 15000.0 ? s_noticeSlot : 0);
    const std::string text = SimpleString(ref);
    snprintf(p.text, sizeof(p.text), "%s", text.c_str());
    NetManager::Get().Broadcast(CH_WORLD, p, true);
    NetLog("sent a planet event's message to the clients: " + EngineBridge::Get().FullPath(o, 12) + " (string " + std::to_string(ref) + ", '" +
           text.substr(0, 60) + "', player " + std::to_string(p.slot) + ")");
}
} // namespace

void SendAction(GalaxyActionOp op, int32_t a, int32_t b, int32_t c, const std::string& path) {
    GalaxyActionPacket p{};
    p.op = op;
    p.requestId = ++s_requestId;
    p.a = a; p.b = b; p.c = c;
    // the path in lower case; a Land adds "|<planet name>" for the host's prompt (the hash covers the path alone)
    const size_t bar = path.find('|');
    const std::string low = LowerG(bar == std::string::npos ? path : path.substr(0, bar));
    const std::string text = bar == std::string::npos ? low : low + path.substr(bar);
    if (!low.empty()) { p.pathHash = Fnv1a32(low.c_str()); strncpy(p.path, text.c_str(), sizeof(p.path) - 1); }
    if (op == GalaxyActionOp::Land) s_landAskName = bar == std::string::npos ? std::string() : path.substr(bar + 1);
    NetManager::Get().SendToHost(CH_WORLD, p, true);
}

void SendResult(uint8_t slot, const GalaxyActionPacket& req, GalaxyActionCode code, int32_t a = 0) {
    GalaxyActionResultPacket r{};
    r.op = req.op; r.requestId = req.requestId; r.result = code; r.a = a;
    NetManager::Get().SendToSlot(slot, CH_WORLD, r, true);
}

const char* OpName(GalaxyActionOp op) {
    switch (op) {
        case GalaxyActionOp::Travel: return "travel";
        case GalaxyActionOp::Survey: return "survey";
        case GalaxyActionOp::Land: return "land";
        default: return "other";
    }
}

// host: a world code we accept (cluster * 10000 + system * 100 + planet)
bool PlausibleWorld(int32_t v) { return v >= 10000 && v < 1000000; }

// host: the live BioSeqEvt_GalaxyMap whose lower-case full path is `path`
UObject* FindGalaxyEvent(const std::string& path) {
    EngineBridge& eb = EngineBridge::Get();
    UClass* cls = eb.FindClass("BioSeqEvt_GalaxyMap");
    TArray<UObject*>* objs = eb.GObjects();
    if (!cls || !objs || !objs->Data) return nullptr;
    for (int32_t i = 0; i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || eb.ClassOf(o) != cls) continue;
        if (LowerG(eb.FullPath(o, 12)) == path) return o;
    }
    return nullptr;
}

bool StartTransmissions(int input, const std::string& why, bool automatic);   // v0.21.62: below (TransmissionTick)

void HostAction(uint8_t slot, const GalaxyActionPacket& p) {
    PortHelm& helm = PortHelm::Get();
    const std::string who = "Player " + std::to_string(slot + 1);
    if (helm.Pilot() != slot) {
        NetLog(who + "'s " + OpName(p.op) + " refused: it doesn't hold the helm");
        SendResult(slot, p, GalaxyActionCode::Busy);
        return;
    }
    if (p.op == GalaxyActionOp::Travel) {
        if (!PlausibleWorld(p.a) || !PlausibleWorld(p.b) || !PlausibleWorld(p.c)) {
            NetLog(who + "'s travel refused: " + std::to_string(p.a) + "/" + std::to_string(p.b) + "/" + std::to_string(p.c) + " isn't a place");
            SendResult(slot, p, GalaxyActionCode::Failed);
            return;
        }
        int32_t oldI45 = 0;
        PlotInt(45, oldI45);
        const bool ok = PortGame::PlotSetInt(13, p.a) && PortGame::PlotSetInt(45, p.b) && PortGame::PlotSetInt(105, p.c);
        NetLog(who + " flew the ship: i13 " + std::to_string(p.a) + ", i45 " + std::to_string(p.b) + ", i105 " + std::to_string(p.c) +
               (ok ? "" : " (a setter refused)"));
        SendResult(slot, p, ok ? GalaxyActionCode::Ok : GalaxyActionCode::Failed);
        // v0.21.62 (DECISIONS a9a9e82d option (a); E2161-1 passed in 001596): the pilot's map wrote i45 = i13 ("Update previous
        // location", GalaxyMap.SetInt_0) right after its TravelScene, and activated its TransitionEvents' System input. Our game runs
        // the same, so the travel's transmission (Century: conversation 1649) plays here and its plot results are the host's; the
        // pilot's own copy of the talk follows our picks (PortTalk: the host's state names the same conversation), and the other
        // clients get our talk as a copy.
        if (ok && p.b == p.a && oldI45 != p.b) StartTransmissions(1, who + "'s travel", true);
        return;
    }
    if (p.op == GalaxyActionOp::Survey) {
        const std::string path = SafeString(p.path);
        if (path.find("galaxymap.planetactivationevents") == std::string::npos || Fnv1a32(path.c_str()) != p.pathHash) {
            NetLog(who + "'s survey refused: '" + path + "' isn't a planet event");
            SendResult(slot, p, GalaxyActionCode::Failed);
            return;
        }
        UObject* evt = FindGalaxyEvent(path);
        APawn* pawn = EngineBridge::Get().PlayerPawn();
        s_noticeSlot = slot;   // v0.21.143 (H3): the message this fires names who surveyed
        s_noticeSlotMs = EngineBridge::NowMs();
        const bool ok = evt && PortGame::ActivateEvent(evt, pawn, pawn, nullptr, 0);
        s_noticeSlotMs = EngineBridge::NowMs();
        NetLog(who + " surveyed: " + path + (ok ? ": fired here (its own plot check pays once)" : evt ? ": refused" : ": no such event here"));
        SendResult(slot, p, ok ? GalaxyActionCode::Ok : GalaxyActionCode::Failed);
        return;
    }
    if (p.op == GalaxyActionOp::Land) {
        // v0.20.125 (001166: a landing is a planet event's Kismet chain, e.g. Luna's PlanetActivationEvents.BioSeqEvt_GalaxyMap_5):
        // the user's rule (11 Nov ~16:25): what starts a mission asks the host first; on yes the host fires the same event
        const std::string full = SafeString(p.path);
        const size_t bar = full.find('|');
        const std::string path = full.substr(0, bar);
        std::string name = bar == std::string::npos ? std::string() : full.substr(bar + 1);
        if (name.empty() || name.size() > 40) name = "a planet";
        if (path.find("galaxymap.planetactivationevents") == std::string::npos || Fnv1a32(path.c_str()) != p.pathHash) {
            NetLog(who + "'s landing refused: '" + path + "' isn't a planet event");
            SendResult(slot, p, GalaxyActionCode::Failed);
            return;
        }
        // v0.20.128 (the user's choice 12 Nov ~option 1): a landing is native (the panel's A, 001175; no call lands for someone else), so
        // on yes the host lands itself: the pilot closes its map (the helm frees 3 s later), the host opens its own (the ship is already
        // in that system: the pilot's travel) and presses Land. Automatic landing is deferred (DESIGN_galaxy_control, "Automatic landing").
        const GalaxyActionPacket req = p;
        const bool asked = PortKismet::Get().AskHostPlayer(slot, "land on " + name, [slot, req, who, name](bool yes, const char* how) {
            if (!yes) { NetLog("the host declined " + who + "'s landing on " + name + " (" + how + ")"); SendResult(slot, req, GalaxyActionCode::Declined); return; }
            s_hostLandName = name;
            s_hostLandSlot = slot;
            s_hostLandMap = req.a;   // v0.21.41: the automatic landing's target
            s_hostLandReq = req;     // v0.21.124 (H5)
            s_autoPhase = 1; s_autoPhaseMs = EngineBridge::NowMs(); s_autoStepMs = 0; s_autoTries = 0; s_autoGoneMs = 0; s_autoReopens = 0;
            s_hostLandUntilMs = EngineBridge::NowMs() + 180000.0;
            s_hostLandShown = false;
            NetLog(who + "'s landing on " + name + ": accepted (" + how + "); the host lands from its own map");
            GameState::Get().SetStatus(who + " wants to land on " + name + ": open the galaxy map when they close theirs, and land there.");
            // v0.21.32 (the 17 Nov H4: "accepting does nothing"): the host's own landing does it; a box says so until then
            PortGame::ShowNotice("LANDING", who + " asked to land on " + name + ". Your ship lands there by itself in a moment: everyone follows.", 20000.0);   // v0.21.41
            SendResult(slot, req, GalaxyActionCode::Ok);
        });
        if (!asked) { NetLog(who + "'s landing on " + name + ": busy (another prompt or a scene)"); SendResult(slot, p, GalaxyActionCode::Busy); return; }
        NetLog(who + " wants to land on " + name + " (" + path + "): asking the host player");
        return;
    }
    NetLog(who + "'s " + OpName(p.op) + " isn't handled in ME1 yet");
    SendResult(slot, p, GalaxyActionCode::Declined);
}

void RegisterNet() {
    if (s_netRegistered) return;
    s_netRegistered = true;
    NetManager& net = NetManager::Get();
    net.RegisterHandler(PacketType::GalaxyAction, [](uint8_t slot, const uint8_t* d, size_t n) {
        if (n != sizeof(GalaxyActionPacket) || !NetManager::Get().IsHost()) return;
        GalaxyActionPacket p;
        memcpy(&p, d, sizeof(p));
        HostAction(slot, p);
    });
    // v0.21.143 (H3): a planet event's message the host's game showed (a survey's result); the pilot's own box already showed it
    net.RegisterHandler(PacketType::GalaxyNotice, [](uint8_t, const uint8_t* d, size_t n) {
        if (n != sizeof(GalaxyNoticePacket) || !NetManager::Get().IsClient()) return;
        GalaxyNoticePacket p;
        memcpy(&p, d, sizeof(p));
        if (p.kind != GalaxyNoticeKind::Message) return;
        if (p.strRef != 0 && p.strRef == s_ownMsgRef && EngineBridge::NowMs() - s_ownMsgMs < 20000.0) {
            NetLog("the host's planet message " + std::to_string(p.strRef) + " was shown here already (our own box)");
            return;
        }
        std::string text = SimpleString(p.strRef);
        if (text.empty()) text = SafeString(p.text);
        // v0.21.166 (automation item 5, the v0.21.143 H3 fix): every survey message the host sends shows here (an empty one was dropped)
        COOP_EXPECT_MSG(!text.empty(), "H3.survey", "the host's planet message " + std::to_string(p.strRef) + " has no text here");
        if (text.empty()) return;
        const NetManager& nm = NetManager::Get();
        const std::string who = p.slot == 0 ? std::string("The host") : nm.SlotName(p.slot).empty() ? "Player " + std::to_string(p.slot + 1) : nm.SlotName(p.slot);
        const bool mine = p.slot != 0 && p.slot == nm.MySlot();
        PortGame::ShowNotice("SURVEY", (mine ? std::string("") : who + " surveyed: ") + text, 10000.0);
        NetLog("showed the host's planet message " + std::to_string(p.strRef) + " ('" + text.substr(0, 60) + "', player " + std::to_string(p.slot) + ")");
    });
    net.RegisterHandler(PacketType::GalaxyActionResult, [](uint8_t, const uint8_t* d, size_t n) {
        if (n != sizeof(GalaxyActionResultPacket) || !NetManager::Get().IsClient()) return;
        GalaxyActionResultPacket r;
        memcpy(&r, d, sizeof(r));
        static const char* kCode[] = { "ok", "declined", "busy (we don't hold the helm)", "failed" };
        const unsigned c = static_cast<unsigned>(r.result);
        NetLog(std::string("the host's answer to our ") + OpName(r.op) + " #" + std::to_string(r.requestId) + ": " + (c < 4 ? kCode[c] : "?"));
        if (r.op != GalaxyActionOp::Land) return;
        const std::string where = s_landAskName.empty() ? std::string("that planet") : s_landAskName;
        switch (r.result) {
            case GalaxyActionCode::Ok:
                GameState::Get().SetStatus("The host lands on " + where + ": close your galaxy map; you follow when the host lands.");
                PortGame::ShowNotice("LANDING", "The host accepted: your galaxy map closes, and the host's ship lands on " + where + ". You follow.", 30000.0);   // v0.21.32/44
                s_closeLeft = 1; s_closeNextMs = EngineBridge::NowMs() + 300.0;   // v0.21.44
                s_closeUntilMs = EngineBridge::NowMs() + 20000.0; s_closeState = -1; s_closeSentMs = 0;   // v0.21.46
                s_clientCover = true;   // v0.21.124 (H5)
                s_clientCoverUntilMs = EngineBridge::NowMs() + 180000.0;
                s_clientCoverEpoch = EngineBridge::Get().WorldEpoch();
                PortGame::SetScreenCover("CLOSING MAP", "The host's ship lands on " + where + " by itself. Please wait: everyone follows.");
                break;
            case GalaxyActionCode::Declined: GameState::Get().SetStatus("The host declined the landing on " + where + "."); PortGame::ShowNotice("LANDING", "The host declined the landing on " + where + ".", 6000.0); break;
            case GalaxyActionCode::Busy: GameState::Get().SetStatus("The host is busy; try the landing again in a moment."); PortGame::ShowNotice("LANDING", "The host is busy: ask again in a moment.", 6000.0); break;
            default:
                GameState::Get().SetStatus("The host couldn't take the landing request.");
                if (s_clientCover) {   // v0.21.124 (H5): the host's automatic landing gave up
                    s_clientCover = false;
                    PortGame::SetScreenCover("", "");
                    PortGame::ShowNotice("LANDING", "The host's ship couldn't land on " + where + " by itself: the host lands by hand. Wait for the host.", 10000.0);
                }
                break;
        }
    });
}


// v0.21.41 (H4 (a), DECISIONS 94cf4d23: after the host's yes the host lands by itself; ME1 QA 001512: a VK_RETURN posted to our
// window opens the selected planet's panel and, on the panel, lands; HandleInputEvent 12 does neither). The steps, each with a
// time-out that hands the landing back to the host's hands with a box:
//  1 the pilot's map closes (the helm is free; the client's box tells it to close),
//  2 our map opens through the CIC use (PortKismet::GalaxyUseOpen), the ship is in the pilot's system (its travel),
//  3 the planet: if the selection isn't the planet whose Map is the request's, `galaxy seek <its tag>`,
//  4 Return opens its panel (state 4); the panel must show the request's PlanetMap, usable,
//  5 Return lands (the game leaves mode 9; the map change takes everyone).
std::string PlanetTagForMap(UObject* cam, int32_t map) {
    UObject* planets = cam ? Field<UObject*>(cam, GalaxyCam_PlanetTable) : nullptr;
    if (!planets || map <= 0) return {};
    for (const Row& r : IndexOf(2, planets).rows) {
        int m = 0;
        if (IntCell(planets, r.id, "Map", m) && m == map) return r.label;
    }
    return {};
}
void AutoLandGiveUp(const std::string& why) {
    Log("GalaxyLE1: automatic landing on " + s_hostLandName + " stopped: " + why + "; the host lands by hand");
    PortGame::ShowNotice("LANDING", "Couldn't land on " + s_hostLandName + " by itself (" + why + "). Open the galaxy map, select " + s_hostLandName +
                         " and press Land: everyone follows.", 60000.0);
    s_autoPhase = 0;
    // v0.21.166 (automation item 5, H4/H5 from v0.21.41/124): the host's automatic landing for a client lands; a give-up is a fail
    const bool landed = false;
    COOP_EXPECT_MSG(landed, "H4.autoland", "on " + s_hostLandName + ": " + why);
    if (NetManager::Get().IsHost()) SendResult(s_hostLandSlot, s_hostLandReq, GalaxyActionCode::Failed);   // v0.21.124 (H5): its cover lifts
}
// v0.21.124 (H5): both screens' covers, every tick (also with no session, so a cover never outlives one)
void LandCoverTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    const bool hostWants = net.IsHost() && s_autoPhase != 0;
    if (hostWants) {
        const std::string who = "Player " + std::to_string(s_hostLandSlot + 1);
        PortGame::SetScreenCover("AUTOLAND IN PROGRESS", "Landing on " + s_hostLandName + " for " + who + ". Please don't touch the galaxy map: everyone follows.");
        s_hostCover = true;
    } else if (s_hostCover) { s_hostCover = false; PortGame::SetScreenCover("", ""); }
    if (s_clientCover && (!net.IsClient() || eb.WorldEpoch() != s_clientCoverEpoch || now > s_clientCoverUntilMs)) {
        // v0.21.166 (automation item 5, H5): the client's cover lifts with the landing (a new world) or the session's end, never by its
        // 3-minute time-out
        COOP_EXPECT_MSG(now <= s_clientCoverUntilMs, "H5.cover", "the client's CLOSING MAP cover was up 180 s with no landing");
        s_clientCover = false;
        PortGame::SetScreenCover("", "");
    }
}
void AutoLandTick(double now) {
    if (!s_autoPhase) return;
    EngineBridge& eb = EngineBridge::Get();
    if (now - s_autoPhaseMs > (s_autoPhase == 1 ? 90000.0 : 20000.0)) { AutoLandGiveUp(s_autoPhase == 1 ? "the pilot's map stayed open" : "a step took too long"); return; }
    if (now < s_autoStepMs) return;
    const int mode = eb.CurrentGameMode();
    UObject* cam = GalaxyCam();
    auto next = [&](int phase, double waitMs) { s_autoPhase = phase; s_autoPhaseMs = now; s_autoStepMs = now + waitMs; };
    // v0.21.235: our map gone in step 3 or 4 (a talk the map started, e.g. a first visit): wait for it, then open it once more
    if ((s_autoPhase == 3 || s_autoPhase == 4) && !cam) {
        if (s_autoGoneMs == 0) {
            s_autoGoneMs = now;
            Log("GalaxyLE1: automatic landing on " + s_hostLandName + ": our map closed in step " + std::to_string(s_autoPhase) + " (game mode " +
                std::to_string(mode) + "); waiting up to 30 s for it to come back");
        }
        s_autoPhaseMs = now;   // the step's own time-out waits too
        if (now - s_autoGoneMs > 30000.0) { AutoLandGiveUp("our map closed"); return; }
        if (mode == 0 && now - s_autoGoneMs > 4000.0 && s_autoReopens < 1) {   // the talk is over and the map stayed shut
            ++s_autoReopens;
            Log("GalaxyLE1: automatic landing on " + s_hostLandName + ": the map didn't come back by itself; opening it again");
            s_autoGoneMs = 0;
            next(1, 0);
        }
        return;
    }
    if (cam && s_autoGoneMs != 0) {
        Log("GalaxyLE1: automatic landing on " + s_hostLandName + ": our map is back after " + std::to_string(static_cast<int>((now - s_autoGoneMs) / 1000.0)) +
            " s; selecting " + s_hostLandName + " again");
        s_autoGoneMs = 0;
        s_autoTries = 0;
        next(3, 1000.0);
        return;
    }
    switch (s_autoPhase) {
        case 1: {
            const uint8_t pilot = PortHelm::Get().Pilot();
            if (pilot != kHelmNobody && pilot != 0) return;   // the pilot's map is still open
            if (mode != 0 && mode != GameMode_Galaxy) return;    // a talk, a menu, combat: wait (the phase's time-out applies)
            Log("GalaxyLE1: automatic landing on " + s_hostLandName + " (Map " + std::to_string(s_hostLandMap) + "): the helm is free, opening our map");
            if (!cam && !PortKismet::Get().GalaxyUseOpen(0)) { AutoLandGiveUp("no galaxy map use here"); return; }
            next(2, 1000.0);
            return;
        }
        case 2: {
            if (!cam) return;
            const int state = Field<int32_t>(cam, GalaxyCam_CurrentState);
            if (state < 3) return;   // flying in (0-2); 3 the system
            next(3, 1500.0);
            return;
        }
        case 3: {
            if (!cam) { AutoLandGiveUp("our map closed"); return; }
            const int state = Field<int32_t>(cam, GalaxyCam_CurrentState);
            if (state == 4) { next(4, 0); return; }
            const std::string tag = PlanetTagForMap(cam, s_hostLandMap);
            // v0.21.42 (me1-qa: X57's Map 200 isn't in the planet table's Map column, 001512): no tag to steer to, so the current
            // selection's panel is opened and step 4 checks that it is the request's Map
            if (tag.empty()) Log("GalaxyLE1: automatic landing: no planet row with Map " + std::to_string(s_hostLandMap) + "; trying the current selection");
            if (!tag.empty() && _stricmp(TagOfActor(Field<UObject*>(cam, GalaxyCam_SelectedObject)).c_str(), tag.c_str()) != 0) {
                if (s_seekPhase) return;   // steering
                if (++s_autoTries > 3) { AutoLandGiveUp("the planet wouldn't take the selection"); return; }
                Log("GalaxyLE1: automatic landing: steering to " + tag);
                Probe("seek " + tag);
                s_autoStepMs = now + 500.0;
                return;
            }
            Log("GalaxyLE1: automatic landing: " + (tag.empty() ? std::string("the selection") : tag) + " selected; Return opens its panel");
            PostKey(VK_RETURN, 120);
            next(4, 1500.0);
            return;
        }
        case 4: {
            if (!cam) { AutoLandGiveUp("our map closed"); return; }
            const int state = Field<int32_t>(cam, GalaxyCam_CurrentState);
            const int planetMap = Field<int32_t>(cam, GalaxyCam_PlanetMap);
            const bool usable = (Field<uint32_t>(cam, GalaxyCam_Flags) & 0x4) != 0;
            if (state != 4) { s_autoTries = 0; next(3, 500.0); return; }   // not open yet: select again
            if (planetMap != s_hostLandMap || !usable) {
                // v0.21.60 (me1-qa 001588: "the panel open is Map 54, not landable, not 54" read oddly)
                AutoLandGiveUp(planetMap != s_hostLandMap
                                   ? "the panel open is Map " + std::to_string(planetMap) + ", not the asked Map " + std::to_string(s_hostLandMap)
                                   : "Map " + std::to_string(planetMap) + "'s panel has no Land in our game (not landable here: the pilot's game may have a plot step ours lacks)");
                return;
            }
            Log("GalaxyLE1: automatic landing: the panel of Map " + std::to_string(planetMap) + " is open; Return lands");
            PostKey(VK_RETURN, 120);
            next(5, 500.0);
            return;
        }
        case 5:
            if (mode == GameMode_Galaxy && cam) {
                if (now - s_autoPhaseMs > 6000.0) { AutoLandGiveUp("the Land press didn't take"); }
                return;
            }
            Log("GalaxyLE1: automatic landing on " + s_hostLandName + ": landed (game mode " + std::to_string(mode) + ")");
            { const bool landed = true; COOP_EXPECT(landed, "H4.autoland"); }   // v0.21.166
            s_autoPhase = 0;
            s_hostLandName.clear();
            return;
    }
}

// host: after we accepted a pilot's landing, our own map open (we hold the helm) -> one reminder of where to land
void HostLandTick(double now) {
    if (s_autoPhase) { AutoLandTick(now); return; }   // v0.21.41: the automatic landing
    if (s_hostLandName.empty()) return;
    if (!NetManager::Get().IsHost() || now > s_hostLandUntilMs) { s_hostLandName.clear(); return; }
    if (s_hostLandShown || PortHelm::Get().Pilot() != 0 || !GalaxyCam()) return;
    s_hostLandShown = true;
    GameState::Get().SetStatus("Land on " + s_hostLandName + " for Player " + std::to_string(s_hostLandSlot + 1) + ": select it and press Land.");
    NetLog("our map is open: reminded the host to land on " + s_hostLandName);
}

// client pilot: our ints settled on a new place for 500 ms (the map's own travel wrote them) -> the host writes the same
void PilotTravelTick(double now) {
    NetManager& net = NetManager::Get();
    if (!net.IsClient() || !PortHelm::Get().WeArePilot()) { s_pilotSeen = false; return; }
    int32_t a = 0, b = 0, c = 0;
    if (!PlotInt(13, a) || !PlotInt(45, b) || !PlotInt(105, c)) return;
    if (!s_pilotSeen) {   // the helm's first tick: where the ship is now is the host's place too
        s_pilotSeen = true;
        s_sentI13 = s_seenI13 = a; s_sentI45 = s_seenI45 = b; s_sentI105 = s_seenI105 = c;
        s_seenMs = now;
        return;
    }
    if (a != s_seenI13 || b != s_seenI45 || c != s_seenI105) { s_seenI13 = a; s_seenI45 = b; s_seenI105 = c; s_seenMs = now; return; }
    if (now - s_seenMs < 500.0 || (a == s_sentI13 && b == s_sentI45 && c == s_sentI105)) return;
    s_sentI13 = a; s_sentI45 = b; s_sentI105 = c;
    SendAction(GalaxyActionOp::Travel, a, b, c, std::string());
    NetLog("we flew the ship: asked the host for i13 " + std::to_string(a) + ", i45 " + std::to_string(b) + ", i105 " + std::to_string(c));
}
} // namespace

std::atomic<uint32_t> g_handleInputName{ 0xFFFFFFFFu };
std::atomic<void*> g_handlerClass{ nullptr };
namespace {
double s_lastLandAskMs = 0;
// v0.21.134 (H1): probe `galaxy apress legacy|game`: legacy = an A press on a landable panel asks the host. v0.21.135 (me1-qa 001813: with
// the presses passed to the game, neither Zoom Out nor Land acted on the client's panel, whose usable flag ClientLandGuardTick clears):
// legacy again by default; mouse clicks still go to the game (v0.21.133). Zoom Out by A/Return on a landable panel stays open (it
// needs the panel's HandleEvent command codes).
bool s_aPressLegacy = true;
int s_clearedMap = 0;          // v0.20.127: the landable panel whose usable flag we keep clear here (its Map id), 0 = none
// v0.21.244 (15 Dec people session note 2, "landing at the galaxy map as player 2 did not work": Alex clicked Therum's Land with
// the mouse 8 times, 18:52-19:02, and nothing was asked, since a panel whose usable flag we clear fires no planet event): a left
// click's release on a landable panel whose Land we keep off asks the host to land if the panel is still open on the same Map
// 450 ms later. Zoom Out's click leaves the panel within ~300 ms (18:52:43: 4 -> 3 in 270 ms), so it asks nothing (v0.21.133).
double s_clickLandAtMs = 0;
int s_clickLandMap = 0;
void AskHostLand(int planetMap, const char* how) {
    const double now = EngineBridge::NowMs();
    const Where w = Read();
    const std::string name = w.planet.empty() ? std::string("this planet") : w.planet;
    if (PortHelm::Get().WeArePilot() && now - s_lastLandAskMs > 3000.0) {
        s_lastLandAskMs = now;
        // the path names the landing's Kismet notice (001166: PlanetActivationEvents.BioSeqEvt_GalaxyMap_5); the host checks it
        SendAction(GalaxyActionOp::Land, planetMap, 0, 0, "bioa_nor10_03_dsg.theworld.persistentlevel.main_sequence.galaxymap.planetactivationevents.bioseqevt_galaxymap_5|" + w.planet);
        NetLog(std::string("our Land ") + how + " on " + name + " (Map " + std::to_string(planetMap) + ") stopped here: asked the host to land");
    } else {
        NetLog(std::string("our Land ") + how + " on " + name + " stopped here (only the host lands" + std::string(PortHelm::Get().WeArePilot() ? "; asked already)" : "; we don't hold the helm)"));
    }
}
}

// v0.20.127 (ME1 QA's 001186: swallowing the panel's A didn't stop the client's landing; the press reaches the native land another
// way): on a client, a landable planet's panel (state 4, a Map) keeps the camera's m_bPlanetUsable clear, as Xawin's was, so its
// Land does nothing here; the press still asks the host (OnHandleInput). Every tick while the panel is up.
// v0.21.236 (H1, diagnostic): probe `galaxy landguard off|on`: off leaves a landable panel's own Land on here (a test of what the
// game does with A/Return on Land and on Zoom Out when the flag is left alone; the planet event still goes through OnActivated)
bool s_landGuardOn = true;
void ClientLandGuardTick() {
    if (!NetManager::Get().IsClient() || !s_landGuardOn) { s_clearedMap = 0; return; }
    UObject* cam = GalaxyCam();
    const int state = cam ? Field<int32_t>(cam, GalaxyCam_CurrentState) : 0;
    const int planetMap = cam ? Field<int32_t>(cam, GalaxyCam_PlanetMap) : -1;
    if (!cam || state != 4 || planetMap <= 0) {
        if (s_clickLandAtMs) { s_clickLandAtMs = 0; NetLog("our click on the landable panel closed it (Zoom Out or another planet): no landing asked"); }
        s_clearedMap = 0;
        return;
    }
    if (s_clickLandAtMs) {   // v0.21.244
        if (planetMap != s_clickLandMap) s_clickLandAtMs = 0;
        else if (EngineBridge::NowMs() >= s_clickLandAtMs) { s_clickLandAtMs = 0; if (s_clearedMap == planetMap) AskHostLand(planetMap, "click"); }
    }
    uint32_t& flags = Field<uint32_t>(cam, GalaxyCam_Flags);
    if (flags & 0x4) {
        flags &= ~0x4u;
        if (s_clearedMap != planetMap) {
            const Where w = Read();
            NetLog("a landable planet's panel here (" + (w.planet.empty() ? std::string("Map ") + std::to_string(planetMap) : w.planet) +
                   "): its Land is the host's, kept off here");
            // v0.21.6 (H4): say how to ask for it (the panel itself offers no Land here)
            if (PortHelm::Get().WeArePilot()) {
                GameState::Get().SetStatus("Landing on " + (w.planet.empty() ? std::string("this planet") : w.planet) +
                                           " is the host's: click the planet or press A to ask the host to land.");
                // v0.21.32 (H4: the panel reads "Survey" here, since its own Land is kept off): what that button does
                PortGame::ShowNotice("LAND", (w.planet.empty() ? std::string("This planet") : w.planet) +
                                     " can be landed on: its button reads Survey here, but pressing it asks the host to land for everyone.", 8000.0);
            }
        }
        s_clearedMap = planetMap;
    } else if (s_clearedMap != planetMap) {
        // v0.21.234 (me1-qa 002806: Therum, done in that career, has no Land, yet the client's press asked the host, which then
        // couldn't land): the mark is only for a panel whose own Land we kept off; a panel the game never offered Land on has none
        s_clearedMap = 0;
    }
}

void NoteHandleEvent(void* handler, const void* parms) {
    static int s_logs = 0;
    if (!parms || s_logs >= 80) return;
    ++s_logs;
    UObject* cam = GalaxyCam();
    const uint8_t cmd = *static_cast<const uint8_t*>(parms);
    const Where w = Read();
    NetLog("galaxy panel HandleEvent " + std::to_string(cmd) + " (camera state " + std::to_string(cam ? Field<int32_t>(cam, GalaxyCam_CurrentState) : -1) +
           ", Map " + std::to_string(cam ? Field<int32_t>(cam, GalaxyCam_PlanetMap) : -1) +
           ((cam && (Field<uint32_t>(cam, GalaxyCam_Flags) & 0x4)) ? ", usable" : ", not usable") + ", land guard " + (s_landGuardOn ? "on" : "off") +
           ", apress " + (s_aPressLegacy ? "legacy" : "game") + "; planet '" + w.planet + "')");
    (void)handler;
}

bool OnHandleInput(void* handler, const void* parms) {
    NetManager& net = NetManager::Get();
    if (!net.IsClient() || !parms) return true;
    const uint8_t ev = *static_cast<const uint8_t*>(parms);   // BioGuiEvents (Engine.txt #8358): 12 BUTTON_A, 34 BUTTON_A_RELEASE
    UObject* cam = GalaxyCam();
    if (!cam) return true;
    const int state = Field<int32_t>(cam, GalaxyCam_CurrentState);
    const int planetMap = Field<int32_t>(cam, GalaxyCam_PlanetMap);
    const bool usable = (Field<uint32_t>(cam, GalaxyCam_Flags) & 0x4) != 0;   // m_bPlanetUsable
    // v0.20.126 (001178's functrace logs first calls only): every input event on a planet's panel, to see what a Land press sends
    static int s_inLogs = 0;
    if (state == 4 && ev > 7 && s_inLogs < 60) {   // not the axes (2-7) or enter/exit
        ++s_inLogs;
        NetLog("galaxy screen input " + std::to_string(ev) + " on a planet panel (Map " + std::to_string(planetMap) + (usable ? ", usable)" : ", not usable)"));
    }
    // v0.21.6 (session 14 Nov H4: Noveria's Land was clicked with the mouse, events 50/52, and nothing was asked): the left mouse
    // button (BIOGUI_EVENT_MOUSE_BUTTON_LEFT 50 / _RELEASE 52, Engine.txt #35079) counts as A on a landable panel too
    // v0.21.133 (H1, the 25 Nov session: "the zoom-out button asks the host to land"): a mouse click anywhere on the panel counted as
    // Land, the zoom-out button's too. Mouse clicks go to the game again; the panel's own button fires its planet event, which
    // OnActivated turns into the host's landing (a pilot on a landable panel), so a clicked Land still asks the host.
    if (ev == 52 && state == 4 && planetMap > 0 && !usable && s_clearedMap == planetMap && s_landGuardOn) {   // v0.21.244 (note 2)
        s_clickLandAtMs = EngineBridge::NowMs() + 450.0;
        s_clickLandMap = planetMap;
        return true;   // the click stays the game's (Zoom Out works); ClientLandGuardTick asks if the panel stays
    }
    if (ev != 12 && ev != 34) return true;
    // v0.21.134 (H1, me1-qa 001810: Return presses whichever panel button is hovered, Zoom Out too): an A/Return press is no longer
    // taken as Land here. It goes to the game: the client's own Land is kept off (its button fires the planet event, which OnActivated
    // turns into the host's landing for a pilot), and every other button works as in the game.
    if (!s_aPressLegacy) return true;
    if (state == 4 && planetMap > 0 && ev == 12 && !(usable || s_clearedMap == planetMap)) {   // v0.21.234 (002806): said, not asked
        const Where w0 = Read();
        NetLog("our press on " + (w0.planet.empty() ? std::string("Map ") + std::to_string(planetMap) : w0.planet) +
               ": its panel offers no Land in our game either; left to the game, the host isn't asked");
    }
    if (state != 4 || planetMap <= 0 || !(usable || s_clearedMap == planetMap)) return true;   // not a landable planet's panel
    if (ev == 34 || ev == 52) return false;   // the press's release goes with it
    AskHostLand(planetMap, "press");
    (void)handler;
    return false;
}

bool OnActivated(void* op, void* cls) {
    NetManager& net = NetManager::Get();
    UObject* o0 = static_cast<UObject*>(op);
    if (cls == g_msgClass.load(std::memory_order_relaxed)) {   // v0.21.143 (H3)
        if (!UnderPlanetEvents(o0) || !net.IsHandshaken()) return true;
        if (net.IsHost()) HostSendMessage(o0);
        else { s_ownMsgRef = Field<int32_t>(o0, ShowMessage_SrText); s_ownMsgMs = EngineBridge::NowMs(); }
        return true;
    }
    if (net.IsHost() && cls == g_areaClass.load(std::memory_order_relaxed))   // v0.21.424
        PortSave::Get().OnAreaTransition(EngineBridge::Get().FNameToString(Field<FNameRaw>(o0, AreaTransition_AreaName)));
    if (!net.IsClient()) return true;
    UObject* o = static_cast<UObject*>(op);
    if (cls == g_areaClass.load(std::memory_order_relaxed)) {
        // a client never travels by the galaxy map's own Kismet (the host lands, everyone follows)
        if (LowerG(EngineBridge::Get().FullPath(o, 12)).find("main_sequence.galaxymap.") == std::string::npos) return true;
        NetLog("skipped our own " + EngineBridge::Get().FullPath(o, 12) + " (the host lands)");
        return false;
    }
    if (!UnderPlanetEvents(o)) return true;
    if (cls == g_pmClass.load(std::memory_order_relaxed)) {
        // a planet's reward runs on the host only (the survey asked of it pays once there; plot sync brings it here)
        NetLog("skipped our own " + EngineBridge::Get().FullPath(o, 12) + " (the host pays a survey)");
        return false;
    }
    if (cls == g_evtClass.load(std::memory_order_relaxed) && PortHelm::Get().WeArePilot()) {
        const std::string path = EngineBridge::Get().FullPath(o, 12);
        // a landable planet's panel (state 4, a Map: Luna 51, Noveria 2; survey planets have -1) means Land, else Survey
        UObject* cam = GalaxyCam();
        const int planetMap = cam ? Field<int32_t>(cam, GalaxyCam_PlanetMap) : -1;
        const Where w = Read();
        if (cam && w.state == 4 && planetMap > 0) {
            if (EngineBridge::NowMs() - s_lastLandAskMs < 3000.0) return true;   // the press asked already (OnHandleInput)
            s_lastLandAskMs = EngineBridge::NowMs();
            SendAction(GalaxyActionOp::Land, planetMap, 0, 0, path + "|" + w.planet);
            NetLog("we asked the host to land on " + (w.planet.empty() ? std::string("this planet") : w.planet) + " (Map " + std::to_string(planetMap) + ", " + path + ")");
        } else {
            SendAction(GalaxyActionOp::Survey, 0, 0, 0, path);
            NetLog("we surveyed: asked the host to fire " + path);
        }
    }
    return true;
}

// v0.21.40 (H4 (a), DECISIONS 94cf4d23: the host lands on its own after its yes; DESIGN_galaxy_control "Automatic landing" step 1):
// which input lands. `galaxy press <event> [hold ms]` calls the map handler's HandleInputEvent(event) and its release (12 A -> 34,
// 50 left mouse -> 52) after `hold`; `galaxy key <vk> [hold ms]` posts WM_KEYDOWN/WM_KEYUP of a virtual key to our own game window
// (UE3's WndProc reads them as a real press). Either one watches the screen for 5 s after: game mode, the camera's state, its
// PlanetMap and usable flag, logged on each change.
namespace {
int s_pressEvent = -1, s_pressVk = -1;
double s_pressUpMs = 0, s_watchUntilMs = 0;
std::string s_watchWas;
HWND OurWindow() {
    struct Find { DWORD pid; HWND hwnd; } f{ GetCurrentProcessId(), nullptr };
    EnumWindows([](HWND h, LPARAM lp) -> BOOL {
        auto* ff = reinterpret_cast<Find*>(lp);
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        if (pid != ff->pid || !IsWindowVisible(h) || GetWindow(h, GW_OWNER)) return TRUE;
        ff->hwnd = h;
        return FALSE;
    }, reinterpret_cast<LPARAM>(&f));
    return f.hwnd;
}
std::string ScreenLine() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* cam = GalaxyCam();
    std::string s = "mode " + std::to_string(eb.CurrentGameMode());
    if (cam) s += ", state " + std::to_string(Field<int32_t>(cam, GalaxyCam_CurrentState)) + ", PlanetMap " + std::to_string(Field<int32_t>(cam, GalaxyCam_PlanetMap)) +
                  ((Field<uint32_t>(cam, GalaxyCam_Flags) & 0x4) ? ", usable" : ", not usable");
    else s += " (no galaxy camera)";
    return s;
}
void PostKeyImpl(int vk, int holdMs) {
    HWND w = OurWindow();
    const BOOL ok = w && PostMessageW(w, WM_KEYDOWN, static_cast<WPARAM>(vk), static_cast<LPARAM>(1u | (MapVirtualKeyW(vk, 0) << 16)));
    Log("GalaxyLE1: key " + std::to_string(vk) + " down " + (ok ? "posted to our window" : "NOT posted (no window)"));
    s_pressVk = vk;
    s_pressUpMs = EngineBridge::NowMs() + std::max(30, std::min(holdMs, 3000));
}
bool SendGuiEvent(int ev) {
    UObject* h = GalaxyCam() ? Handler() : nullptr;
    if (!h) return false;
    Sdk::GuiHandleInputEvent p{ static_cast<uint8_t>(ev), {}, 1.0f };
    return EngineBridge::Get().Call(h, "HandleInputEvent", "BioSFHandler", &p);
}
void PressTick(double now) {
    if (s_pressUpMs > 0 && now >= s_pressUpMs) {
        s_pressUpMs = 0;
        if (s_pressEvent >= 0) {
            const int up = s_pressEvent == 12 ? 34 : s_pressEvent == 50 ? 52 : -1;
            if (up >= 0) Log("GalaxyProbe: press: release " + std::to_string(up) + (SendGuiEvent(up) ? " sent" : " NOT sent (no map handler)"));
            s_pressEvent = -1;
        }
        if (s_pressVk >= 0) {
            HWND w = OurWindow();
            const BOOL ok = w && PostMessageW(w, WM_KEYUP, static_cast<WPARAM>(s_pressVk), static_cast<LPARAM>(0xC0000001u | (MapVirtualKeyW(s_pressVk, 0) << 16)));
            Log("GalaxyProbe: key: up " + std::to_string(s_pressVk) + (ok ? " posted" : " NOT posted"));
            s_pressVk = -1;
        }
    }
    if (s_watchUntilMs > 0) {
        const std::string line = ScreenLine();
        if (line != s_watchWas) { Log("GalaxyProbe: watch: " + line); s_watchWas = line; }
        if (now > s_watchUntilMs) { s_watchUntilMs = 0; Log("GalaxyProbe: watch: done (" + line + ")"); }
    }
}
} // namespace

void PostKey(int vk, int holdMs) { PostKeyImpl(vk, holdMs); }   // v0.21.41 (the automatic landing)

// v0.21.44: the client's map closes after the host's yes (Escape backs out one level at a time: panel -> system -> galaxy -> closed)
void ClientCloseMapTick(double now) {
    if (s_closeLeft <= 0 || now < s_closeNextMs) return;
    UObject* cam = GalaxyCam();
    if (!cam) { Log("GalaxyLE1: our map is closed for the host's landing"); s_closeLeft = 0; return; }
    if (now > s_closeUntilMs) {
        Log("GalaxyLE1: our map is still open after 20 s of Escapes: close it by hand for the host's landing");
        PortGame::ShowNotice("LANDING", "Close your galaxy map (Escape) so the host's ship can land.", 10000.0);
        s_closeLeft = 0;
        return;
    }
    const int state = Field<int32_t>(cam, GalaxyCam_CurrentState);
    // the last Escape still working: the camera hasn't left its state yet (at most 2.5 s per press)
    if (s_closeSentMs > 0 && state == s_closeState && now - s_closeSentMs < 2500.0) return;
    s_closeState = state;
    s_closeSentMs = now;
    s_closeNextMs = now + 400.0;   // the camera starts moving before the next look
    PostKeyImpl(VK_ESCAPE, 100);
}

// v0.21.61 (the user's decision 24 Nov ~08:44, DECISIONS a9a9e82d: the host's game plays a travel's transmission if it can do so
// with no soft lock). The galaxy map's travel chain (BIOA_NOR10_03_DSG GalaxyMap: TravelScene -> SetInt_0 "Update previous
// location") activates the sequence GalaxyMap.TransitionEvents ("Play incoming audio transmissions", inputs Cluster / System /
// Planet). Its plot checks pick a talk (System -> PMCheckConditional_19 "SP119 - Century system?" -> StartConversation_22, conversation
// 1649 sp119_transmission_dlg, "Hackett asks PC to find Major Kyle"); its Finished output then restores input and unpauses the map
// (BioToggleCinematicMode_7 -> PauseGalaxyMap_6), which a host whose map is closed must not run. Probe `galaxy transmission
// cluster|system|planet`: on our game, TransitionEvents' input with its two output links disabled (Finished, Resume Music), the
// talk it starts watched, the links restored when it is over; the game mode logged after, to see that we walk again.
namespace {
UObject* s_txSeq = nullptr;
uint32_t s_txFlags[2] = { 0, 0 };
int s_txLinks = 0;
double s_txStartMs = 0, s_txQuietMs = 0, s_txAfterMs = 0;
int32_t s_txConv = 0;
UObject* TransitionEventsSeq() {
    EngineBridge& eb = EngineBridge::Get();
    UClass* cls = eb.FindClass("Sequence");
    TArray<UObject*>* objs = eb.GObjects();
    for (int32_t i = 0; cls && objs && objs->Data && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !eb.IsA(o, cls) || eb.IsPendingKill(o) || strcmp(eb.Name(o), "TransitionEvents") != 0) continue;
        if (LowerG(eb.FullPath(o, 8)).find("galaxymap.transitionevents") != std::string::npos) return o;
    }
    return nullptr;
}
void TxRestore(const char* why) {
    EngineBridge& eb = EngineBridge::Get();
    if (s_txSeq && eb.IsLiveObject(s_txSeq)) {
        auto& outs = Field<TArray<uint8_t>>(s_txSeq, SeqOp_OutputLinks);
        for (int k = 0; k < s_txLinks && outs.Data && k < outs.Count; ++k)
            Field<uint32_t>(outs.Data + static_cast<size_t>(k) * SeqOutputLink_Stride, SeqOutputLink_Flags) = s_txFlags[k];
    }
    Log(std::string("GalaxyLE1: transmission over (") + why + "): TransitionEvents' outputs restored; game mode " +
        PortGame::ModeName(eb.CurrentGameMode()) + (s_txConv ? ", conversation " + std::to_string(s_txConv) + " played" : std::string(", no conversation")));
    s_txSeq = nullptr;
    s_txAfterMs = EngineBridge::NowMs() + 3000.0;
}
void TransmissionTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (s_txAfterMs > 0 && now > s_txAfterMs) {
        s_txAfterMs = 0;
        Log(std::string("GalaxyLE1: transmission +3 s: game mode ") + PortGame::ModeName(eb.CurrentGameMode()));
    }
    if (!s_txSeq) return;
    if (!eb.IsLiveObject(s_txSeq)) { s_txSeq = nullptr; Log("GalaxyLE1: transmission: TransitionEvents went away (a load)"); return; }
    PortGame::ConvState c;
    const bool talking = PortGame::ReadConversation(c) && c.active && !c.ended;
    if (talking && c.resRef != s_txConv) { s_txConv = c.resRef; Log("GalaxyLE1: transmission: conversation " + std::to_string(c.resRef) + " started"); }
    const bool busy = talking || (Field<uint32_t>(s_txSeq, SeqOp_Flags) & 0x1u);
    if (busy) s_txQuietMs = 0;
    else if (!s_txQuietMs) s_txQuietMs = now;
    if (s_txQuietMs && now - s_txQuietMs > 2000.0 && now - s_txStartMs > 3000.0) TxRestore(s_txConv ? "the talk ended" : "nothing played");
    else if (now - s_txStartMs > 600000.0) TxRestore("10 minutes");
}
// v0.21.61 probe / v0.21.62 a pilot's travel on the host: TransitionEvents' input on our game with its outputs off (see above)
bool StartTransmissions(int input, const std::string& why, bool automatic) {
    EngineBridge& eb = EngineBridge::Get();
    const char* tag = automatic ? "GalaxyLE1: " : "GalaxyProbe: ";
    if (s_txSeq) { Log(std::string(tag) + "transmission for " + why + ": one is still being watched"); return false; }
    UObject* seq = TransitionEventsSeq();
    if (!seq) { Log(std::string(tag) + "transmission for " + why + ": no GalaxyMap.TransitionEvents here (the CIC's BIOA_NOR10_03_DSG not loaded); the pilot's game plays it"); return false; }
    PortGame::ConvState c;
    if (automatic && PortGame::ReadConversation(c) && c.active && !c.ended) {
        Log(std::string(tag) + "transmission for " + why + ": not run, a conversation (" + std::to_string(c.resRef) + ") is running here; the pilot's game plays it");
        return false;
    }
    if (automatic && GalaxyCam()) { Log(std::string(tag) + "transmission for " + why + ": not run, our own map is open (its own chain runs it)"); return false; }
    const int mode = eb.CurrentGameMode();
    auto& outs = Field<TArray<uint8_t>>(seq, SeqOp_OutputLinks);
    s_txLinks = outs.Data ? std::min<int>(outs.Count, 2) : 0;
    for (int k = 0; k < s_txLinks; ++k) {
        uint32_t& f = Field<uint32_t>(outs.Data + static_cast<size_t>(k) * SeqOutputLink_Stride, SeqOutputLink_Flags);
        s_txFlags[k] = f;
        f |= SeqOutputLink_bDisabled;
    }
    int32_t i13 = 0, i45 = 0, i105 = 0;
    PlotInt(13, i13); PlotInt(45, i45); PlotInt(105, i105);
    Parms::ForceActivateInput f{ input };
    const bool ok = eb.Call(seq, "ForceActivateInput", "SequenceOp", &f);
    s_txSeq = ok ? seq : nullptr;
    s_txConv = 0; s_txQuietMs = 0; s_txStartMs = EngineBridge::NowMs();
    Log(std::string(tag) + "transmission for " + why + " (input " + std::to_string(input) + ") on " + eb.FullPath(seq, 8) + ": " + (ok ? "activated" : "REFUSED") +
        " with " + std::to_string(s_txLinks) + " output link(s) off; game mode " + PortGame::ModeName(mode) + "; i13 " + std::to_string(i13) + " i45 " +
        std::to_string(i45) + " i105 " + std::to_string(i105));
    if (!ok) { s_txSeq = seq; TxRestore("not activated"); }
    return ok;
}
} // namespace

void Tick() {
    EngineBridge& eb = EngineBridge::Get();
    PressTick(EngineBridge::NowMs());   // v0.21.40
    if (NetManager::Get().IsClient()) ClientCloseMapTick(EngineBridge::NowMs());   // v0.21.44
    if (!g_evtClass.load(std::memory_order_relaxed)) g_evtClass.store(eb.FindClass("BioSeqEvt_GalaxyMap"));
    if (!g_pmClass.load(std::memory_order_relaxed)) g_pmClass.store(eb.FindClass("BioSeqAct_PMExecuteTransition"));
    if (!g_areaClass.load(std::memory_order_relaxed)) g_areaClass.store(eb.FindClass("BioSeqAct_AreaTransition"));
    if (!g_msgClass.load(std::memory_order_relaxed)) g_msgClass.store(eb.FindClass("BioSeqAct_ShowMessage"));
    if (!g_handlerClass.load(std::memory_order_relaxed)) g_handlerClass.store(eb.FindClass("BioSFHandler_GalaxyMap"));
    if (g_handleInputName.load(std::memory_order_relaxed) == 0xFFFFFFFFu) {
        static double s_tryMs = 0;
        if (EngineBridge::NowMs() > s_tryMs) {
            s_tryMs = EngineBridge::NowMs() + 2000.0;
            FNameRaw n{};
            if (eb.FindName("HandleInputEvent", n)) g_handleInputName.store(n.Index);
        }
    }
    RegisterNet();
    TransmissionTick(EngineBridge::NowMs());   // v0.21.61
    if (NetManager::Get().IsActive()) PilotTravelTick(EngineBridge::NowMs());
    if (NetManager::Get().IsActive()) ClientLandGuardTick();
    if (NetManager::Get().IsActive()) HostLandTick(EngineBridge::NowMs());
    LandCoverTick(EngineBridge::NowMs());   // v0.21.124 (H5)
    if (s_seekPhase) { SeekTick(); return; }
    if (!s_nudgeMode) return;
    const double now = EngineBridge::NowMs();
    UObject* h = (GalaxyCam() != nullptr) ? Handler() : nullptr;
    if (now > s_nudgeUntilMs || !h) {
        if (h) {
            Field<float>(h, GalaxyHandler_LeftStickX) = 0; Field<float>(h, GalaxyHandler_LeftStickY) = 0;
            Field<float>(h, GalaxyHandler_CursorDeltaX) = 0; Field<float>(h, GalaxyHandler_CursorDeltaY) = 0;
        }
        UObject* cam = GalaxyCam();
        Log(std::string("GalaxyProbe: nudge done; selected object ") + TagOfActor(cam ? Field<UObject*>(cam, GalaxyCam_SelectedObject) : nullptr));
        s_nudgeMode = 0;
        return;
    }
    if (s_nudgeMode == 1) { Field<float>(h, GalaxyHandler_LeftStickX) = s_nudgeX; Field<float>(h, GalaxyHandler_LeftStickY) = s_nudgeY; }
    else { Field<float>(h, GalaxyHandler_CursorDeltaX) = s_nudgeX; Field<float>(h, GalaxyHandler_CursorDeltaY) = s_nudgeY; }
}

namespace { int s_confirmLogs = 0; }

bool OnTravelConfirm(void* handler, const void* parms) {
    EngineBridge& eb = EngineBridge::Get();
    const auto* p = static_cast<const Parms::TravelConfirm*>(parms);
    UObject* cam = GalaxyCam();
    const Where w = Read();
    int32_t i13 = 0, i45 = 0, i105 = 0;
    PlotInt(13, i13); PlotInt(45, i45); PlotInt(105, i105);
    if (s_confirmLogs < 60) {
        ++s_confirmLogs;
        char b[300];
        snprintf(b, sizeof b, "bAPressed %u, nContext %d; camera state %d, PlanetMap %d, ExitMap %d, ActiveWorld %d, HighlightWorld %d; i13 %d i45 %d i105 %d",
                 p->bAPressed, p->nContext, w.state, cam ? Field<int32_t>(cam, GalaxyCam_PlanetMap) : -9, cam ? Field<int32_t>(cam, GalaxyCam_ExitMap) : -9,
                 cam ? Field<int32_t>(cam, GalaxyCam_ActiveWorld) : -9, cam ? Field<int32_t>(cam, GalaxyCam_HighlightWorld) : -9, i13, i45, i105);
        Log("GalaxyLE1: TravelConfirm on " + eb.NameWithNumber(static_cast<UObject*>(handler)) + ": " + b + "; at '" + w.cluster + "' / '" +
            w.system + "' / '" + w.planet + "'; selected object " + TagOfActor(cam ? Field<UObject*>(cam, GalaxyCam_SelectedObject) : nullptr));
    }
    if (p->bAPressed) PortHelm::Get().NoteTravel();   // v0.21.53 (H4): a relay jump's scene keeps the helm
    return true;
}

void Probe(const std::string& arg) {
    EngineBridge& eb = EngineBridge::Get();
    const int mode = eb.CurrentGameMode();
    if (arg.rfind("landguard", 0) == 0) {   // v0.21.236 (H1, diagnostic)
        s_landGuardOn = arg.find("off") == std::string::npos;
        Log(std::string("Probe: galaxy landguard ") + (s_landGuardOn ? "on: a landable panel's Land is kept off here (as before)" : "off: a landable panel's own Land stays on here (test only)"));
        return;
    }
    if (arg.rfind("apress", 0) == 0) {   // v0.21.134 (H1)
        s_aPressLegacy = arg.find("legacy") != std::string::npos;
        Log(std::string("Probe: galaxy apress ") + (s_aPressLegacy ? "legacy: an A press on a landable panel asks the host" : "game: A presses go to the game (Land through the planet event)"));
        return;
    }
    if (arg.rfind("transmission", 0) == 0) {   // v0.21.61: see TransmissionTick
        const std::string which = arg.size() > 13 ? arg.substr(13) : std::string("system");
        StartTransmissions(which == "cluster" ? 0 : which == "planet" ? 2 : 1, "the probe (" + which + ")", false);
        return;
    }
    // v0.20.119 (galaxy-map control R3): the ship's place in plot ints (8 Nov: i105 70000/70200/70202, i13, i45, i74), map open
    // or not. `galaxy ints` reads them, `galaxy setint <index> <value>` writes one through the plot table's setter.
    if (arg == "ints") {
        UObject* t = PortGame::PlotTable();
        std::string line;
        for (int idx : { 13, 45, 74, 105 }) {
            int32_t v = 0;
            line += " i" + std::to_string(idx) + "=" + (PlotInt(idx, v) ? std::to_string(v) : std::string("?"));
        }
        Log("GalaxyProbe: plot ints (table " + std::string(t ? "found" : "none") + "):" + line);
        return;
    }
    if (arg.rfind("setint ", 0) == 0) {
        int idx = -1, val = 0;
        if (sscanf(arg.c_str() + 7, "%d %d", &idx, &val) != 2 || idx < 0) { Log("GalaxyProbe: usage galaxy setint <index> <value>"); return; }
        int32_t before = 0;
        const bool had = PlotInt(idx, before);
        const bool ok = PortGame::PlotSetInt(idx, val);
        Log("GalaxyProbe: setint i" + std::to_string(idx) + " " + (had ? std::to_string(before) : std::string("?")) + " -> " + std::to_string(val) +
            (ok ? "" : " (refused)"));
        return;
    }
    // v0.20.119 (R4/R5): `galaxy fire <path filter> [n]`: fire the n-th (default the first) BioSeqEvt_GalaxyMap whose path or
    // comment holds the filter, as the game does (PortGame::ActivateEvent, our pawn as originator and instigator); `galaxy fire
    // <filter> list` lists the matches (path, comment). A survey event's chain checks its own plot state first.
    // v0.20.121 (R5-2, 001145: clicks don't move the map's selection on Runt): `galaxy landable` lists planets with a Map
    // (their system, cluster and the i13/i45/i105 code of that system); `galaxy select <tag>` makes a drawn object the selection.
    if (arg == "landable") {
        UObject* c = GalaxyCam();
        if (!c) { Log("GalaxyProbe: landable: open the map first (the tables are the camera's)"); return; }
        UObject* clusters = Field<UObject*>(c, GalaxyCam_ClusterTable);
        UObject* systems = Field<UObject*>(c, GalaxyCam_SystemTable);
        UObject* planets = Field<UObject*>(c, GalaxyCam_PlanetTable);
        const Index& sx = IndexOf(1, systems);
        const Index& cx = IndexOf(0, clusters);
        auto labelOf = [](const Index& x, int id, int& parent) { for (const Row& r : x.rows) if (r.id == id) { parent = r.parent; return r.label; } parent = 0; return std::string(); };
        auto num = [](const std::string& l) { size_t i = l.size(); while (i > 0 && isdigit(static_cast<unsigned char>(l[i - 1]))) --i; return i < l.size() ? atoi(l.c_str() + i) : 0; };
        int n = 0;
        for (const Row& r : IndexOf(2, planets).rows) {
            int map = 0;
            if (!IntCell(planets, r.id, "Map", map) || map <= 0) continue;
            int sysParent = 0, cluParent = 0;
            const std::string sl = labelOf(sx, r.parent, sysParent);
            const std::string cl = labelOf(cx, sysParent, cluParent);
            const int code = num(cl) * 10000 + num(sl) * 100;
            if (n++ < 60)
                Log("GalaxyProbe: landable planet row " + std::to_string(r.id) + " " + r.label + " '" + RowName(planets, r.id) + "' Map " + std::to_string(map) +
                    " in system " + std::to_string(r.parent) + " " + sl + " '" + RowName(systems, r.parent) + "', cluster " + std::to_string(sysParent) + " " + cl +
                    " '" + RowName(clusters, sysParent) + "': galaxy setint 13/45/105 " + std::to_string(code));
        }
        Log("GalaxyProbe: landable: " + std::to_string(n) + " planet(s) with a Map");
        return;
    }
    // v0.20.122 (001151: the selection field is overwritten before Return acts): `galaxy highlight <n>` writes the camera's
    // m_nHighlightWorld, as Kismet's BioSeqAct_HighlightGalaxyMapObject (its only property, SFXGame.txt #18693) would.
    if (arg.rfind("nudge ", 0) == 0) {
        char kind[16] = {0}; float x = 0, y = 0; int ms = 500;
        if (sscanf(arg.c_str() + 6, "%15s %f %f %d", kind, &x, &y, &ms) < 3) { Log("GalaxyProbe: usage galaxy nudge stick|cursor <x> <y> [ms]"); return; }
        s_handlerScanMs = 0;
        if (!GalaxyCam() || !Handler()) { Log("GalaxyProbe: nudge: open the map first"); return; }
        s_nudgeMode = _stricmp(kind, "cursor") == 0 ? 2 : 1;
        s_nudgeX = x; s_nudgeY = y;
        s_nudgeUntilMs = EngineBridge::NowMs() + std::max(50, std::min(ms, 10000));
        Log(std::string("GalaxyProbe: nudge ") + (s_nudgeMode == 1 ? "stick" : "cursor") + " " + std::to_string(x) + " " + std::to_string(y) + " for " +
            std::to_string(ms) + " ms");
        return;
    }
    if (arg.rfind("press ", 0) == 0 || arg.rfind("key ", 0) == 0) {   // v0.21.40 (H4 (a) step 1)
        const bool key = arg[0] == 'k';
        int v = -1, hold = 120;
        if (sscanf(arg.c_str() + (key ? 4 : 6), "%d %d", &v, &hold) < 1 || v < 0 || v > 255) { Log("GalaxyProbe: usage galaxy press <event> [hold ms] | galaxy key <vk> [hold ms]"); return; }
        hold = std::max(30, std::min(hold, 3000));
        s_watchWas = ScreenLine();
        Log("GalaxyProbe: " + std::string(key ? "key" : "press") + " " + std::to_string(v) + ": before: " + s_watchWas);
        if (key) {
            HWND w = OurWindow();
            const BOOL ok = w && PostMessageW(w, WM_KEYDOWN, static_cast<WPARAM>(v), static_cast<LPARAM>(1u | (MapVirtualKeyW(v, 0) << 16)));
            Log("GalaxyProbe: key: down " + std::to_string(v) + (ok ? " posted to our window" : " NOT posted (no window)"));
            s_pressVk = v;
        } else {
            const bool ok = SendGuiEvent(v);
            Log("GalaxyProbe: press: HandleInputEvent(" + std::to_string(v) + ") " + (ok ? "called" : "NOT called (no map handler)"));
            s_pressEvent = v;
        }
        const double now = EngineBridge::NowMs();
        s_pressUpMs = now + hold;
        s_watchUntilMs = now + 5000.0;
        return;
    }
    if (arg.rfind("seek ", 0) == 0) {
        UObject* c = GalaxyCam();
        s_handlerScanMs = 0;
        if (!c || !Handler()) { Log("GalaxyProbe: seek: open the map first"); return; }
        const std::string want = arg.substr(5);
        UObject* target = nullptr;
        for (size_t off : { GalaxyCam_ScaleformObjects, GalaxyCam_DynamicObjects }) {
            auto& arr = Field<TArray<UObject*>>(c, off);
            if (!arr.Data || arr.Count <= 0 || arr.Count > 2000) continue;
            for (int i = 0; i < arr.Count && !target; ++i) if (_stricmp(TagOfActor(arr.Data[i]).c_str(), want.c_str()) == 0) target = arr.Data[i];
        }
        UObject* cross = Field<UObject*>(c, GalaxyCam_CrossHairObject);
        if (!target || !cross || !eb.IsLiveObject(cross)) { Log("GalaxyProbe: seek: " + std::string(!target ? "no drawn object tagged " + want : "no crosshair actor")); return; }
        s_seekTag = TagOfActor(target);
        s_seekTarget = target;
        s_seekPhase = 1; s_seekTicks = 0;
        s_seekStartMs = s_seekPhaseMs = EngineBridge::NowMs();
        s_seekFrom = eb.Location(static_cast<AActor*>(cross));
        const FVector t = eb.Location(static_cast<AActor*>(target));
        char b[200];
        snprintf(b, sizeof b, "crosshair at (%.0f, %.0f, %.0f), target %s at (%.0f, %.0f, %.0f)", s_seekFrom.X, s_seekFrom.Y, s_seekFrom.Z,
                 eb.NameWithNumber(target).c_str(), t.X, t.Y, t.Z);
        Log("GalaxyProbe: seek " + s_seekTag + ": " + b);
        return;
    }
    if (arg.rfind("planetmap ", 0) == 0) {
        UObject* c = GalaxyCam();
        if (!c) { Log("GalaxyProbe: planetmap: open the map first"); return; }
        const int n = atoi(arg.c_str() + 10);
        const int before = Field<int32_t>(c, GalaxyCam_PlanetMap);
        Field<int32_t>(c, GalaxyCam_PlanetMap) = n;
        Log("GalaxyProbe: planetmap: m_nPlanetMap " + std::to_string(before) + " -> " + std::to_string(n));
        return;
    }
    if (arg.rfind("highlight ", 0) == 0) {
        UObject* c = GalaxyCam();
        if (!c) { Log("GalaxyProbe: highlight: open the map first"); return; }
        const int n = atoi(arg.c_str() + 10);
        const int before = Field<int32_t>(c, GalaxyCam_HighlightWorld);
        Field<int32_t>(c, GalaxyCam_HighlightWorld) = n;
        Log("GalaxyProbe: highlight: m_nHighlightWorld " + std::to_string(before) + " -> " + std::to_string(n) + "; `galaxy info` in a moment shows what the camera made of it");
        return;
    }
    if (arg.rfind("select ", 0) == 0) {
        UObject* c = GalaxyCam();
        if (!c) { Log("GalaxyProbe: select: open the map first"); return; }
        const std::string want = arg.substr(7);
        std::string seen;
        for (size_t off : { GalaxyCam_ScaleformObjects, GalaxyCam_DynamicObjects }) {
            auto& arr = Field<TArray<UObject*>>(c, off);
            if (!arr.Data || arr.Count <= 0 || arr.Count > 2000) continue;
            for (int i = 0; i < arr.Count; ++i) {
                const std::string tag = TagOfActor(arr.Data[i]);
                if (tag.empty()) continue;
                if (seen.size() < 600) seen += " " + tag;
                if (_stricmp(tag.c_str(), want.c_str()) != 0) continue;
                Field<UObject*>(c, GalaxyCam_SelectedObject) = arr.Data[i];
                Log("GalaxyProbe: select: " + eb.NameWithNumber(arr.Data[i]) + " (tag " + tag + ") is the selected object now; press Return or Space to open it");
                return;
            }
        }
        Log("GalaxyProbe: select: no drawn object tagged '" + want + "'; drawn:" + seen);
        return;
    }
    if (arg.rfind("confirm", 0) == 0) {   // v0.20.120 (R5): `galaxy confirm <bAPressed 0|1> <nContext>`: TravelConfirm on our map's handler
        unsigned a1 = 1; int ctx = 0;
        sscanf(arg.c_str() + 7, "%u %d", &a1, &ctx);
        s_handlerScanMs = 0;
        UObject* h = Handler();
        if (!h) { Log("GalaxyProbe: confirm: no BioSFHandler_GalaxyMap (open the map first)"); return; }
        Parms::TravelConfirm p{ a1 ? 1u : 0u, ctx };
        const bool ok = eb.Call(h, "TravelConfirm", "BioSFHandler_GalaxyMap", &p);
        Log("GalaxyProbe: confirm " + std::to_string(a1) + " " + std::to_string(ctx) + " on " + eb.NameWithNumber(h) + (ok ? "" : " (refused)"));
        return;
    }
    if (arg.rfind("fire ", 0) == 0) {
        std::string rest = arg.substr(5), filter, extra;
        { std::istringstream in(rest); in >> filter; std::getline(in, extra); }
        while (!extra.empty() && extra[0] == ' ') extra.erase(0, 1);
        const bool list = extra == "list";
        const int want = (!list && !extra.empty()) ? atoi(extra.c_str()) : 0;
        UClass* cls = eb.FindClass("BioSeqEvt_GalaxyMap");
        TArray<UObject*>* objs = eb.GObjects();
        if (!cls || !objs || !objs->Data) { Log("GalaxyProbe: fire: no BioSeqEvt_GalaxyMap class loaded"); return; }
        const std::string f = LowerG(filter);
        int n = 0;
        for (int32_t i = 0; i < objs->Count; ++i) {
            UObject* o = objs->Data[i];
            if (!o || eb.ClassOf(o) != cls || eb.NameWithNumber(o).rfind("Default__", 0) == 0) continue;
            const std::string path = eb.FullPath(o, 12);
            const std::string comment = ObjComment(o);
            if (LowerG(path + " " + comment).find(f) == std::string::npos) continue;
            if (list) { if (n < 40) Log("GalaxyProbe: fire match " + std::to_string(n) + ": " + path + " '" + comment + "'"); ++n; continue; }
            if (n++ != want) continue;
            APawn* pawn = eb.PlayerPawn();
            const bool ok = PortGame::ActivateEvent(o, pawn, pawn, nullptr, 0);
            Log("GalaxyProbe: fired " + path + " '" + comment + "'" + (ok ? "" : " (refused)"));
            return;
        }
        Log("GalaxyProbe: fire '" + filter + "': " + std::to_string(n) + " match(es)" + (list ? "" : ", none fired"));
        return;
    }
    UObject* cam = GalaxyCam();
    if (!cam) { Log("GalaxyProbe: no galaxy camera (game mode " + std::to_string(mode) + "; the map is mode 9)"); return; }
    const int state = Field<int32_t>(cam, GalaxyCam_CurrentState);
    char b[400];
    snprintf(b, sizeof b, "state %d, ActiveWorld %d, HighlightWorld %d, PlanetMap %d, ExitMap %d, ScanRange %d, flags 0x%X",
             state, Field<int32_t>(cam, GalaxyCam_ActiveWorld), Field<int32_t>(cam, GalaxyCam_HighlightWorld),
             Field<int32_t>(cam, GalaxyCam_PlanetMap), Field<int32_t>(cam, GalaxyCam_ExitMap), Field<int32_t>(cam, GalaxyCam_ScanRange),
             Field<uint32_t>(cam, GalaxyCam_Flags));
    Log(std::string("GalaxyProbe: ") + eb.NameWithNumber(cam) + ": " + b);
    UObject* h = Handler();
    Log("GalaxyProbe: handler " + (h ? eb.NameWithNumber(h) + " flags " + Hex(Field<uint32_t>(h, GalaxyHandler_Flags)) + " (1 closing planet, 2 msg box, 4 planet panel)"
                                     : std::string("not found")));
    Log("GalaxyProbe: selected object " + ActorLine(Field<UObject*>(cam, GalaxyCam_SelectedObject)));
    Log("GalaxyProbe: selected cluster " + ActorLine(Field<UObject*>(cam, GalaxyCam_SelectedCluster)));
    Log("GalaxyProbe: selected system " + ActorLine(Field<UObject*>(cam, GalaxyCam_SelectedSystem)));
    Log("GalaxyProbe: selected planet " + ActorLine(Field<UObject*>(cam, GalaxyCam_SelectedPlanet)));
    struct T { const char* what; size_t off; } tables[] = { { "cluster", GalaxyCam_ClusterTable }, { "system", GalaxyCam_SystemTable },
                                                           { "planet", GalaxyCam_PlanetTable }, { "map", GalaxyCam_MapTable } };
    for (const T& t : tables) {
        UObject* tab = Field<UObject*>(cam, t.off);
        Log(std::string("GalaxyProbe: ") + t.what + " table " + (tab && eb.IsLiveObject(tab) ? eb.FullPath(tab) : std::string("none")));
    }
    UObject* planets = Field<UObject*>(cam, GalaxyCam_PlanetTable);
    UObject* systems = Field<UObject*>(cam, GalaxyCam_SystemTable);
    UObject* clusters = Field<UObject*>(cam, GalaxyCam_ClusterTable);
    // the int fields as rows of each table (which one names the selection is what this probe is for)
    struct F { const char* what; size_t off; } fields[] = { { "ActiveWorld", GalaxyCam_ActiveWorld }, { "HighlightWorld", GalaxyCam_HighlightWorld } };   // v0.20.125: PlanetMap/ExitMap are Map ids, not rows (001165)
    for (const F& f : fields) {
        const int row = Field<int32_t>(cam, f.off);
        if (row <= 0) continue;
        int sys = 0, clu = 0;
        const bool hasSys = IntCell(planets, row, "System", sys);
        Log("GalaxyProbe: " + std::string(f.what) + " " + std::to_string(row) + " as a planet row: '" + RowName(planets, row) + "' label '" +
            StringCell(planets, row, "Label") + "'" + (hasSys ? ", System " + std::to_string(sys) + " '" + RowName(systems, sys) + "'" : std::string()) +
            "; as a system row: '" + RowName(systems, row) + "'" + (IntCell(systems, row, "Cluster", clu) ? ", Cluster " + std::to_string(clu) + " '" +
            RowName(clusters, clu) + "'" : std::string()) + "; as a cluster row: '" + RowName(clusters, row) + "'");
    }
    if (arg.rfind("row ", 0) == 0) {   // v0.20.117: `galaxy row <cluster|system|planet|map> <id>`: every column of one row
        char which[16] = {0}; int id = 0;
        if (sscanf(arg.c_str() + 4, "%15s %d", which, &id) != 2) { Log("GalaxyProbe: usage galaxy row <cluster|system|planet|map> <id>"); return; }
        size_t off = 0;
        for (const T& t : tables) if (_stricmp(t.what, which) == 0) off = t.off;
        UObject* tab = off ? Field<UObject*>(cam, off) : nullptr;
        if (!tab || !eb.IsLiveObject(tab)) { Log(std::string("GalaxyProbe: no ") + which + " table"); return; }
        std::string line;
        int cols = 0;
        for (int c = 0; c < 300; ++c) {
            Parms::Bio2DAColumnName cn{}; cn.nColumn = c;
            if (!eb.Call(tab, "GetColumnName", "Bio2DA", &cn) || (cn.ReturnValue.Index == 0 && cn.ReturnValue.Number == 0)) break;
            const std::string col = eb.FNameToString(cn.ReturnValue);
            ++cols;
            Parms::Bio2DAIntNumN pi{}; pi.nRowID = id; pi.sColumn = cn.ReturnValue;
            Parms::Bio2DAFloatNumN pf{}; pf.nRowID = id; pf.sColumn = cn.ReturnValue;
            std::string v;
            if (eb.Call(tab, "GetIntEntryNumN", "Bio2DA", &pi) && pi.ReturnValue) v = std::to_string(pi.nEntry);
            else if (eb.Call(tab, "GetFloatEntryNumN", "Bio2DA", &pf) && pf.ReturnValue) { char fb[32]; snprintf(fb, sizeof fb, "%g", pf.fEntry); v = fb; }
            else v = "'" + StringCell(tab, id, col.c_str(), false) + "'";
            if (v == "''") continue;
            line += " " + col + "=" + v;
            if (line.size() > 700) { Log("GalaxyProbe: " + std::string(which) + " row " + std::to_string(id) + ":" + line); line.clear(); }
        }
        Log("GalaxyProbe: " + std::string(which) + " row " + std::to_string(id) + " (" + std::to_string(cols) + " columns):" + line);
        return;
    }
    if (arg == "tables") {   // the first rows of each table by row number (Bio2DANumberedRows: ids, not indices)
        for (const T& t : tables) {
            UObject* tab = Field<UObject*>(cam, t.off);
            int shown = 0;
            for (int row = 1; row < 4000 && shown < 12; ++row) {
                const std::string label = StringCell(tab, row, "Label", false);
                if (label.empty()) continue;
                ++shown;
                Log(std::string("GalaxyProbe: ") + t.what + " row " + std::to_string(row) + " label '" + label + "' name '" + RowName(tab, row) + "'");
            }
        }
    }
    {
        const char* what[3] = { "cluster", "system", "planet" };
        size_t offs[3] = { GalaxyCam_ClusterTable, GalaxyCam_SystemTable, GalaxyCam_PlanetTable };
        for (int i = 0; i < 3; ++i) {
            const Index& x = IndexOf(i, Field<UObject*>(cam, offs[i]));
            std::string first;
            for (size_t k = 0; k < x.rows.size() && k < 6; ++k)
                first += " " + std::to_string(x.rows[k].id) + "=" + x.rows[k].label + (i ? "^" + std::to_string(x.rows[k].parent) : std::string());
            Log(std::string("GalaxyProbe: ") + what[i] + " index: " + std::to_string(x.rows.size()) + " rows (" + x.how + "); first:" + first);
        }
        // v0.20.118 (E117-1: X57's system row 2009 isn't in the system table): which GalaxyMap 2DA objects are loaded
        if (TArray<UObject*>* objs = eb.GObjects()) {
            std::string parts;
            int n = 0;
            for (int32_t i = 0; objs->Data && i < objs->Count && n < 24; ++i) {
                UObject* o = objs->Data[i];
                if (!o || !eb.IsA(o, "Bio2DA")) continue;
                const std::string nm = eb.NameWithNumber(o);
                if (nm.find("GalaxyMap") == std::string::npos || nm.rfind("Default__", 0) == 0) continue;
                ++n;
                parts += " " + eb.FullPath(o);
            }
            Log("GalaxyProbe: loaded GalaxyMap tables (" + std::to_string(n) + "):" + parts);
        }
        Log("GalaxyProbe: tags: cluster '" + TagOfActor(Field<UObject*>(cam, GalaxyCam_SelectedCluster)) + "', system '" +
            TagOfActor(Field<UObject*>(cam, GalaxyCam_SelectedSystem)) + "', planet '" + TagOfActor(Field<UObject*>(cam, GalaxyCam_SelectedPlanet)) +
            "', object '" + TagOfActor(Field<UObject*>(cam, GalaxyCam_SelectedObject)) + "'");
    }
    const Where w = Read();
    Log("GalaxyProbe: Read(): open " + std::to_string(w.open) + ", state " + std::to_string(w.state) + ", planet panel " + std::to_string(w.planetPanel) +
        ", cluster '" + w.cluster + "', system '" + w.system + "', planet '" + w.planet + "'");
}

// v0.20.116: the shared hook (PortGame::GalaxySupport, ME2 v0.19.147): what the clients' galaxy box says (host side, 4 a second).
// States 1-4 are the galaxy, a cluster, a system, a planet's panel (E115-1, 001110-001117); state 4 is orbiting. ME1's survey has no state of its own
// seen yet, so no kGalaxyScanning.
namespace {
// v0.20.118 (E117-1, 001123: the relay jump's movie left mode 9 for ~5 s, so the clients' box went away and came back): right
// after the map, while a cinematic or movie (modes 6, 8) plays in the same world, the last place is kept (60 s at most).
PortGame::GalaxyWhere s_last;
double s_lastOpenMs = 0;
bool WhereLE1(PortGame::GalaxyWhere& out) {
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    const Where w = Read();
    if (!w.open) {
        const int mode = eb.CurrentGameMode();
        const double since = now - s_lastOpenMs;
        if (s_lastOpenMs > 0 && (mode == 6 || mode == 8) && since < 60000.0 && eb.MsSinceWorldStart() > since) { out = s_last; return true; }
        s_lastOpenMs = 0;
        return false;
    }
    out.cluster = w.cluster; out.system = w.system; out.planet = w.planet;
    out.state = !w.planet.empty() ? kGalaxyOrbiting : (!w.system.empty() || !w.cluster.empty()) ? kGalaxyFlying : kGalaxyOn;
    static int s_lastState = -2;
    static std::string s_lastKey;
    static int s_logs = 0;
    const std::string key = std::to_string(out.state) + "|" + w.cluster + "|" + w.system + "|" + w.planet + "|" + std::to_string(w.planetPanel);
    if ((w.state != s_lastState || key != s_lastKey) && s_logs < 80) {
        ++s_logs;
        Log("GalaxyLE1: camera state " + std::to_string(w.state) + (w.planetPanel ? " (planet panel)" : "") + " -> active " +
            std::to_string(out.state) + ": '" + w.cluster + "' / '" + w.system + "' / '" + w.planet + "'");
    }
    s_lastState = w.state; s_lastKey = key;
    s_last = out; s_lastOpenMs = now;
    return true;
}
const PortGame::GalaxySupport kGalaxySupportLE1{ &WhereLE1 };
const bool s_galaxyRegistered = (PortGame::RegisterGalaxySupport(&kGalaxySupportLE1), true);
} // namespace

} // namespace GalaxyLE1
} // namespace ME3Coop
