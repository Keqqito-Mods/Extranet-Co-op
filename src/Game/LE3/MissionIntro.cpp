#include "MissionIntro.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <sstream>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Util/Validation.hpp"
#include "SquadMenu.hpp"
#include "GameState.hpp"
#include "ClassScan.hpp"
#include "Util/KeyNames.hpp"
#include "SaveSync.hpp"
#include "SquadManager.hpp"
#include "WorldSync.hpp"
#include "StateNet.hpp"
#include "StuckWatch.hpp"


namespace ME3Coop {

using namespace Sdk;

static std::string Lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

MissionIntro& MissionIntro::Get() {
    static MissionIntro instance;
    return instance;
}

UObject* MissionIntro::FindTeamSelect() {
    EngineBridge& eb = EngineBridge::Get();
    UClass* cls = eb.FindClass("SFXGUI_TeamSelect");
    TArray<UObject*>* objs = eb.GObjects();
    if (!cls || !objs) return nullptr;
    ClassScan is(cls);   // v0.21.196
    for (int32_t i = 0; i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || !is.Is(o) || eb.IsPendingKill(o) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
        if (Field<uint32_t>(o, TeamSelect_Flags358) & TeamSelect_bIsFinished) continue;
        return o;
    }
    return nullptr;
}

UObject* MissionIntro::PlotTable() {
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.WorldInfo() || !eb.IsA(eb.WorldInfo(), "BioWorldInfo")) return nullptr;
    Parms::ObjectReturn g{};
    if (!eb.Call(eb.WorldInfo(), "GetGlobalVariables", "BioWorldInfo", &g)) return nullptr;
    return static_cast<UObject*>(g.ReturnValue);
}

// holdtest (measures only; nothing is paused): when the armed screen closes, note the time; when the
// world changes (the mission loads), log the gap. A long gap means a hold could fit after the confirm.
void MissionIntro::HoldTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (m_holdArmed) {
        const bool worldChanged = eb.WorldEpoch() != m_holdEpoch;
        // Mode first: the screen object is only read while the GUI mode (and so the screen) is still up.
        const bool closed = worldChanged || eb.CurrentGameMode() != 9 || eb.IsPendingKill(m_holdGui) ||
                            (Field<uint32_t>(m_holdGui, TeamSelect_Flags358) & TeamSelect_bIsFinished);
        if (!closed) return;
        m_holdArmed = false;
        m_holdGui = nullptr;
        if (worldChanged) { Log("MissionIntro: holdtest: the world changed before we saw the screen close"); return; }
        m_holdClosedMs = now;
        Log("MissionIntro: holdtest: squad screen closed on " + eb.MapName() + " (game mode " + std::to_string(eb.CurrentGameMode()) +
            "); timing until the mission world");
        return;
    }
    if (m_holdClosedMs <= 0) return;
    if (eb.WorldEpoch() != m_holdEpoch) {
        char line[200];
        snprintf(line, sizeof(line), "MissionIntro: holdtest: new world %s %.0f ms after the squad screen closed", eb.MapName().c_str(), now - m_holdClosedMs);
        Log(line);
        m_holdClosedMs = 0;
    } else if (now - m_holdClosedMs > 120000.0) {
        Log("MissionIntro: holdtest: no new world within 2 minutes of the squad screen closing");
        m_holdClosedMs = 0;
    }
}

void MissionIntro::Tick() {
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    HoldTick(now);
    HostIntroTick(now);                        // v0.14.0 (stage 9 F3)
    ArrivalHoldTick(now);                      // v0.21.203 (S4): after HostIntroTick (it clears the line) and WorldSync's pause release
    ClientIntroTick(now);
    LoadoutTick(now);                          // v0.18.3 (P9): after ClientIntroTick (it resets the cover each tick)
    InMapTick(now);                            // v0.21.250 (E188-1)
    if (eb.WorldEpoch() != m_epoch) { m_epoch = eb.WorldEpoch(); m_seenGui = nullptr; }
    // Only while a menu is up (GameMode_GUI): a full GObjects pass costs a few ms, too much every 2 s in play.
    if (now < m_nextCheckMs || eb.InMission() || !eb.InGame() || eb.CurrentGameMode() != 9) return;
    m_nextCheckMs = now + 2000.0;
    UObject* gui = FindTeamSelect();
    if (!gui || gui == m_seenGui) return;
    m_seenGui = gui;
    const HostSaveInfo s = SaveSync::Get().NewestSave();
    Log("MissionIntro: squad selection opened on " + eb.MapName() + "; newest save: " +
        (s.valid ? s.career + "\\" + s.file + " (" + std::to_string(s.ageSeconds) + " s old)" : std::string("none")));
    Describe(gui);
    OnHostSquadScreen(gui);                    // v0.14.0 (stage 9 F3)
}

void MissionIntro::Describe(UObject* gui) {
    EngineBridge& eb = EngineBridge::Get();
    auto& party = Field<TArray<int32_t>>(gui, TeamSelect_Party);
    std::string p;
    for (int i = 0; party.Data && i < std::min(party.Count, 8); ++i) p += " " + std::to_string(party.Data[i]);
    Log("MissionIntro: " + eb.NameWithNumber(gui) + " party [" + p + " ] (capacity " + std::to_string(party.Max) + "), game mode " +
        std::to_string(eb.CurrentGameMode()));
    UObject* pool = Field<UObject*>(gui, TeamSelect_HenchmenPool);
    UObject* gv = PlotTable();
    if (!pool) { Log("MissionIntro:   no HenchmenPool"); return; }
    auto& ids = Field<TArray<uint8_t>>(pool, TeamSelectData_HenchIdentities);
    for (int i = 0; ids.Data && i < std::min(ids.Count, 16); ++i) {
        const uint8_t* e = ids.Data + static_cast<size_t>(i) * SelectIdentity_Stride;
        const FNameRaw tag = *reinterpret_cast<const FNameRaw*>(e + SelectIdentity_MemberTag);
        const FNameRaw inParty = *reinterpret_cast<const FNameRaw*>(e + SelectIdentity_InPartyPlotLabel);
        const FNameRaw avail = *reinterpret_cast<const FNameRaw*>(e + SelectIdentity_AvailablePlotLabel);
        int in = -1, av = -1;
        if (gv) {
            Parms::PlotGetBoolByName q{ inParty, 0 };
            if (eb.Call(gv, "GetBoolByName", "BioGlobalVariableTable", &q)) in = q.ReturnValue ? 1 : 0;
            Parms::PlotGetBoolByName r{ avail, 0 };
            if (eb.Call(gv, "GetBoolByName", "BioGlobalVariableTable", &r)) av = r.ReturnValue ? 1 : 0;
        }
        Log("MissionIntro:   id " + std::to_string(*reinterpret_cast<const int32_t*>(e + SelectIdentity_MemberId)) + " tag " +
            eb.FNameToString(tag) + " | in party " + eb.FNameToString(inParty) + "=" + std::to_string(in) + " | available " +
            eb.FNameToString(avail) + "=" + std::to_string(av));
    }
    // v0.18.2 (P8): the outfit choices (one plot int per squadmate).
    auto& apps = Field<TArray<uint8_t>>(pool, TeamSelectData_SelectAppearances);
    std::string list;
    for (int i = 0; apps.Data && i < std::min(apps.Count, 48); ++i) {
        const uint8_t* e = apps.Data + static_cast<size_t>(i) * AppearanceSet_Stride;
        const FNameRaw label = *reinterpret_cast<const FNameRaw*>(e + AppearanceSet_PlotLabel);
        int cur = -999;
        if (gv) {
            Parms::PlotGetIntByName q{ label, 0 };
            if (eb.Call(gv, "GetIntByName", "BioGlobalVariableTable", &q)) cur = q.ReturnValue;
        }
        list += " " + eb.FNameToString(*reinterpret_cast<const FNameRaw*>(e + AppearanceSet_MemberTag)) + ":" + eb.FNameToString(label) +
                "=" + std::to_string(*reinterpret_cast<const int32_t*>(e + AppearanceSet_Value)) + "(id " +
                std::to_string(*reinterpret_cast<const int32_t*>(e + AppearanceSet_AppearanceId)) + ", now " + std::to_string(cur) + ")";
    }
    Log("MissionIntro:   " + std::to_string(apps.Count) + " outfits:" + list);
}

// FinalizeParty without the GUI: in-party plot bool per identity, then ExitScreen().
bool MissionIntro::Pick(UObject* gui, const std::string& a, const std::string& b) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pool = Field<UObject*>(gui, TeamSelect_HenchmenPool);
    UObject* gv = PlotTable();
    if (!pool || !gv) { Log("MissionIntro: pick: no HenchmenPool or plot table"); return false; }
    auto& ids = Field<TArray<uint8_t>>(pool, TeamSelectData_HenchIdentities);
    const std::string wa = Lower(a), wb = Lower(b);
    int chosen = 0;
    std::string names;
    for (int i = 0; ids.Data && i < std::min(ids.Count, 16); ++i) {
        const uint8_t* e = ids.Data + static_cast<size_t>(i) * SelectIdentity_Stride;
        const std::string tag = Lower(eb.FNameToString(*reinterpret_cast<const FNameRaw*>(e + SelectIdentity_MemberTag)));
        const bool want = (!wa.empty() && tag.find(wa) != std::string::npos) || (!wb.empty() && tag.find(wb) != std::string::npos);
        Parms::PlotSetBoolByName s{ *reinterpret_cast<const FNameRaw*>(e + SelectIdentity_InPartyPlotLabel), want ? 1u : 0u };
        eb.Call(gv, "SetBoolByName", "BioGlobalVariableTable", &s);
        if (want) { ++chosen; names += " " + tag; }
    }
    if (chosen == 0) { Log("MissionIntro: pick: no identity tag contains '" + a + "' or '" + b + "' (nothing exited)"); return false; }
    const bool exited = eb.Call(gui, "ExitScreen", "SFXGUI_TeamSelect", nullptr);
    Log("MissionIntro: picked" + names + "; ExitScreen " + (exited ? "called" : "FAILED") + " (the mission should load next)");
    return exited;
}

void MissionIntro::ProbeTeamSelect(const std::string& args) {
    std::istringstream in(args);
    std::string cmd, a, b;
    in >> cmd >> a >> b;
    if (Lower(cmd) == "open") {                  // v0.18.2 (P8 functrace check): open squad selection without the galaxy map
        EngineBridge& eb = EngineBridge::Get();
        UClass* cls = eb.FindClass("SFXGUIInteraction");
        TArray<UObject*>* objs = eb.GObjects();
        UObject* gi = nullptr;
        for (int32_t i = 0; cls && objs && i < objs->Count && !gi; ++i) {
            UObject* o = objs->Data[i];
            if (o && eb.IsA(o, cls) && !eb.IsPendingKill(o) && strncmp(eb.Name(o), "Default__", 9) != 0) gi = o;
        }
        if (!gi || !eb.PC()) { Log("MissionIntro: teamselect open: no SFXGUIInteraction or player controller"); return; }
        Parms::ShowPartySelect p{ eb.PC(), nullptr };
        const bool ok = eb.Call(gi, "ShowPartySelect", "SFXGUIInteraction", &p);
        Log("MissionIntro: teamselect open: ShowPartySelect " + std::string(ok ? "called" : "FAILED") + " -> " +
            (p.ReturnValue ? eb.NameWithNumber(static_cast<UObject*>(p.ReturnValue)) : std::string("None")));
        return;
    }
    if (Lower(cmd) == "loadout") {               // v0.18.3 (P9, one PC with `sim client 1`): the loadout screen as in the intro
        if (!NetManager::Get().IsClient()) { Log("MissionIntro: teamselect loadout: client only (sim client 1)"); return; }
        EngineBridge& eb = EngineBridge::Get();
        ArmLoadoutWatch(EngineBridge::NowMs(), 120000.0, "probe");
        // A stand-in for the mission's op: the first SFXSeqAct_LaunchWeaponSelection loaded here (the Normandy's weapon
        // bench), started on input 0 (Launch) as the mission's Kismet does.
        UClass* opClass = eb.FindClass("SFXSeqAct_LaunchWeaponSelection");
        TArray<UObject*>* objs = eb.GObjects();
        UObject* op = nullptr;
        for (int32_t i = 0; opClass && objs && objs->Data && i < objs->Count && !op; ++i) {
            UObject* o = objs->Data[i];
            if (!o || !eb.IsA(o, opClass) || eb.IsPendingKill(o) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
            if (Lower(eb.FullPath(o, 12)).rfind("gui_sf_", 0) == 0) continue;   // the prefab's archetype, not a placed op
            op = o;
        }
        if (!op) { Log("MissionIntro: teamselect loadout: no SFXSeqAct_LaunchWeaponSelection loaded here (only watching)"); return; }
        Parms::ForceActivateInput f{ 0 };
        const bool ok = eb.Call(op, "ForceActivateInput", "SequenceOp", &f);
        Log("MissionIntro: teamselect loadout: started " + eb.FullPath(op, 12) + " on input 0 (Launch): " + (ok ? "OK" : "FAILED"));
        return;
    }
    if (Lower(cmd) == "weapons") {               // v0.21.12 (ME3 QA 001494: a relay click on Confirm only highlights it): close the open
        EngineBridge& eb = EngineBridge::Get();  // weapon loadout screen with its own Exit, as a client's intro does; either side
        UClass* cls = eb.FindClass("SFXGUI_WeaponSelection");
        TArray<UObject*>* objs = eb.GObjects();
        UObject* ws = nullptr;
        for (int32_t i = 0; cls && objs && objs->Data && i < objs->Count && !ws; ++i) {
            UObject* o = objs->Data[i];
            if (!o || !eb.IsA(o, cls) || eb.IsPendingKill(o) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
            Parms::BoolReturn open{ 0 };
            if (eb.Call(o, "IsOpen", "SFXGUIMovie", &open) && open.ReturnValue) ws = o;
        }
        if (!ws) { Log("MissionIntro: teamselect weapons: no open weapon loadout screen (SFXGUI_WeaponSelection)"); return; }
        const bool loaded = (Field<uint32_t>(ws, WeaponSelection_Flags40C) & WeaponSelection_bLoadoutLoaded) != 0;
        if (!loaded) { Log("MissionIntro: teamselect weapons: " + eb.NameWithNumber(ws) + " hasn't loaded its loadout yet; try again in a few seconds"); return; }
        const bool called = eb.Call(ws, "Exit", "SFXGUI_WeaponSelection", nullptr);
        Log("MissionIntro: teamselect weapons: " + eb.NameWithNumber(ws) + " Exit " + (called ? "called (the mission should load next)" : "FAILED"));
        return;
    }
    if (Lower(cmd) == "record") {                // v0.21.12 (ME3 QA 001495: the host's launch stopped at the squad record): close the
        EngineBridge& eb = EngineBridge::Get();  // open squad record the game's way (ExShutdownRecord), as a client's launch does
        UClass* cls = eb.FindClass("SFXGUI_SquadRecord");
        TArray<UObject*>* objs = eb.GObjects();
        int closed = 0;
        for (int32_t i = 0; cls && objs && objs->Data && i < objs->Count; ++i) {
            UObject* o = objs->Data[i];
            if (!o || !eb.IsA(o, cls) || eb.IsPendingKill(o) || strncmp(eb.Name(o), "Default__", 9) == 0) continue;
            Parms::BoolReturn open{ 0 };
            if (!eb.Call(o, "IsOpen", "SFXGUIMovie", &open) || !open.ReturnValue) continue;
            const bool called = eb.Call(o, "ExShutdownRecord", "SFXGUI_SquadRecord", nullptr);
            Log("MissionIntro: teamselect record: " + eb.NameWithNumber(o) + " ExShutdownRecord " + (called ? "called" : "FAILED"));
            ++closed;
        }
        if (!closed) Log("MissionIntro: teamselect record: no open squad record (SFXGUI_SquadRecord)");
        return;
    }
    UObject* gui = FindTeamSelect();
    if (gui && Lower(cmd) == "cancel") {         // v0.18.2: what the game does when the confirm box's Cancel is pressed
        Log(std::string("MissionIntro: teamselect cancel: ASCancelConfirmation ") +
            (EngineBridge::Get().Call(gui, "ASCancelConfirmation", "SFXGUI_TeamSelect", nullptr) ? "called" : "FAILED"));
        return;
    }
    if (!gui) { Log("MissionIntro: no open squad selection screen (SFXGUI_TeamSelect)"); return; }
    if (Lower(cmd) == "pick") { Pick(gui, a, b); return; }
    // v0.21.80 (me3-qa 002966, B.7: "pick" sets the plot bools and calls ExitScreen, which no player can do and which never
    // reaches the hold): "confirm [a] [b]" answers the screen's confirm box with Accept as the A button does. The screen's
    // Party is set to the named squadmates first (else it keeps the screen's own pick); our hold sees it as it sees a
    // player's (our probe runs inside our tick, where the hook lets our own calls pass), then FinalizeParty runs with its answer.
    if (Lower(cmd) == "confirm") {
        EngineBridge& eb = EngineBridge::Get();
        auto& party = Field<TArray<int32_t>>(gui, TeamSelect_Party);
        if (!a.empty()) {
            const std::vector<Ident> idents = ReadIdents(gui);
            int32_t want[2] = { -1, -1 };
            int n = 0;
            for (const std::string& w : { Lower(a), Lower(b) }) {
                if (w.empty()) continue;
                for (const Ident& id : idents)
                    if (Lower(eb.FNameToString(id.tag)).find(w) != std::string::npos && n < 2 && id.id != want[0]) { want[n++] = id.id; break; }
            }
            if (n == 0) { Log("MissionIntro: teamselect confirm: no identity tag contains '" + a + "' or '" + b + "'"); return; }
            // v0.21.81 (me3-qa 002970: the screen opens with an empty Party, capacity 0): the screen's own pick, as Flash calls
            // it when the player picks two: ExSelectParty fills Party and opens the game's confirm box (ConfirmParty), whose
            // Accept the player presses; that Accept reaches FinalizeParty through the hook, so the hold sees it
            Parms::ExSelectParty sp{ want[0], want[1] };
            const bool picked = eb.Call(gui, "ExSelectParty", "SFXGUI_TeamSelect", &sp);
            Log("MissionIntro: teamselect confirm " + a + (b.empty() ? "" : " " + b) + ": ExSelectParty(" + IdentName(want[0]) + ", " + IdentName(want[1]) +
                ") " + (picked ? "called" : "FAILED") + "; Party now " + std::to_string(party.Count) +
                "; the game's confirm box is up: press its Accept key (or 'teamselect confirm' with no names answers it here)");
            return;
        }
        if (!party.Data || party.Count == 0) { Log("MissionIntro: teamselect confirm: the screen's Party is empty (name the squad: teamselect confirm <a> <b>)"); return; }
        Parms::FinalizeParty f{ 1u, 0 };
        OnFinalizeParty(gui, f);
        const bool ok = eb.Call(gui, "FinalizeParty", "SFXGUI_TeamSelect", &f);
        Log("MissionIntro: teamselect confirm: Party [" + std::to_string(party.Count > 0 && party.Data ? party.Data[0] : -1) + " " +
            std::to_string(party.Count > 1 && party.Data ? party.Data[1] : -1) + "]; FinalizeParty(" + (f.bAPressed ? "Accept" : "Cancel, held") +
            ") " + (ok ? "called" : "FAILED"));
        return;
    }
    if (Lower(cmd) == "follow") {                // v0.14.0 (F3, single PC with `sim client 1`): as if we had loaded the chapter save
        if (!NetManager::Get().IsClient()) { Log("MissionIntro: teamselect follow: client only (sim client 1)"); return; }
        m_client = ClientState::AtScreen;
        m_clientSinceMs = EngineBridge::NowMs();
        m_haveParty = false;
        Log("MissionIntro: teamselect follow: at our squad selection; `inject intro phase=2 party=<tag>,<tag>` launches with that squad");
        return;
    }
    if (Lower(cmd) == "hold") {                  // v0.18.2 (P8, one PC with `sim host 1`): the hard hold without the chapter-save step
        if (!NetManager::Get().IsHost()) { Log("MissionIntro: teamselect hold: host only (sim host 1)"); return; }
        EngineBridge& eb = EngineBridge::Get();
        m_host = HostState::Holding;
        m_hostGui = gui;
        m_hostSinceMs = EngineBridge::NowMs();
        m_hostEpoch = eb.WorldEpoch();
        for (auto& p : m_progress) p = IntroProgress::GaveUp;
        for (bool& r : m_reported) r = false;
        m_held = m_startWithout = m_canStartWithout = false;
        m_heldIds[0] = m_heldIds[1] = -1;
        m_idents = ReadIdents(gui);
        std::string outfits;
        for (const Ident& i : m_idents) if (i.hasAppearance) outfits += " " + eb.FNameToString(i.tag) + ":" + eb.FNameToString(i.appearance);
        Log("MissionIntro: teamselect hold: holding as if the chapter save went out (" + std::to_string(m_idents.size()) +
            " henchmen; outfit labels:" + outfits + "); `inject introready from=1 progress=1|2|0` moves Player 2");
        return;
    }
    if (Lower(cmd) == "holdtest") {
        m_holdArmed = true;
        m_holdGui = gui;
        m_holdEpoch = EngineBridge::Get().WorldEpoch();
        m_holdClosedMs = 0;
        Log("MissionIntro: holdtest armed: confirm a squad (or teamselect pick); the time until the mission loads is logged");
        return;
    }
    Describe(gui);
}


// ===========================================================================
// v0.14.0 (stage 9 F3): the client plays the mission intro, with a soft hold on the host.
// ===========================================================================
namespace {
const char* ProgressName(uint8_t p) {
    switch (p) {
    case IntroProgress::Loading: return "loading";
    case IntroProgress::AtSquadScreen: return "at squad selection";
    case IntroProgress::Launched: return "launched";
    case IntroProgress::InMission: return "in the mission";
    default: return "joins after the intro";
    }
}
bool IsShipMap(const std::string& map) { return Lower(map).rfind("biop_nor", 0) == 0; }
}

void MissionIntro::Initialize() {
    NetManager& net = NetManager::Get();
    net.RegisterHandler(PacketType::IntroState, [this](uint8_t, const uint8_t* d, size_t) {
        IntroStatePacket p; memcpy(&p, d, sizeof(p));
        if (NetManager::Get().IsClient()) HandleState(p);
    });
    net.RegisterHandler(PacketType::IntroReady, [this](uint8_t slot, const uint8_t* d, size_t) {
        IntroReadyPacket p; memcpy(&p, d, sizeof(p));
        if (NetManager::Get().IsHost()) HandleReady(slot, p);
    });
}

void MissionIntro::OnSessionEnded() {
    m_host = HostState::Idle;
    m_hostGui = nullptr;
    m_idents.clear();
    for (auto& p : m_progress) p = IntroProgress::GaveUp;
    for (bool& r : m_reported) r = false;
    m_held = m_startWithout = m_canStartWithout = false;
    m_client = ClientState::Idle;
    m_haveParty = false;
    m_cover = false;
    m_line.clear();
    m_loadoutWatchUntilMs = m_loadoutClosedMs = 0;   // v0.18.3 (P9)
    m_loadoutGui = m_loadoutOp = nullptr;
    m_inMap = InMap::None;                           // v0.21.250
    m_inMapGui = nullptr;
}

// v0.18.2: the henchmen with their in-party and outfit plot labels (the outfit label from the first SelectAppearances
// entry with the same tag; every outfit of a squadmate sets the same int).
std::vector<MissionIntro::Ident> MissionIntro::ReadIdents(UObject* gui) {
    std::vector<Ident> out;
    UObject* pool = gui ? Field<UObject*>(gui, TeamSelect_HenchmenPool) : nullptr;
    if (!pool) return out;
    auto& ids = Field<TArray<uint8_t>>(pool, TeamSelectData_HenchIdentities);
    auto& apps = Field<TArray<uint8_t>>(pool, TeamSelectData_SelectAppearances);
    for (int i = 0; ids.Data && i < std::min(ids.Count, 16); ++i) {
        const uint8_t* e = ids.Data + static_cast<size_t>(i) * SelectIdentity_Stride;
        Ident id;
        id.tag = *reinterpret_cast<const FNameRaw*>(e + SelectIdentity_MemberTag);
        id.inParty = *reinterpret_cast<const FNameRaw*>(e + SelectIdentity_InPartyPlotLabel);
        id.id = *reinterpret_cast<const int32_t*>(e + SelectIdentity_MemberId);
        for (int k = 0; apps.Data && k < std::min(apps.Count, 64) && !id.hasAppearance; ++k) {
            const uint8_t* a = apps.Data + static_cast<size_t>(k) * AppearanceSet_Stride;
            const FNameRaw t = *reinterpret_cast<const FNameRaw*>(a + AppearanceSet_MemberTag);
            if (t.Index != id.tag.Index || t.Number != id.tag.Number) continue;
            id.appearance = *reinterpret_cast<const FNameRaw*>(a + AppearanceSet_PlotLabel);
            id.hasAppearance = true;
        }
        out.push_back(id);
    }
    return out;
}

std::string MissionIntro::IdentName(int32_t id) const {
    for (const Ident& i : m_idents) {
        if (i.id != id) continue;
        std::string t = EngineBridge::Get().FNameToString(i.tag);
        if (const SquadmateInfo* info = GetSquadmateInfo(SquadmateFromActorTag(t))) return info->name;   // "EDI", "Liara T'Soni"
        if (Lower(t).rfind("hench_", 0) == 0) t = t.substr(6);
        if (!t.empty()) t[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(t[0])));
        return t;
    }
    return "#" + std::to_string(id);
}

void MissionIntro::OnHostSquadScreen(UObject* gui) {
    NetManager& net = NetManager::Get();
    EngineBridge& eb = EngineBridge::Get();
    if (!net.IsHost() || net.ConnectedClientCount() == 0 || !GameState::Get().Settings().introCoop.load()) return;
    if (m_host != HostState::Idle || !IsShipMap(eb.MapName())) return;
    m_host = HostState::WaitSave;
    m_hostSinceMs = EngineBridge::NowMs();
    m_hostGui = gui;
    m_hostEpoch = eb.WorldEpoch();
    for (auto& p : m_progress) p = IntroProgress::GaveUp;
    for (bool& r : m_reported) r = false;
    m_held = m_startWithout = m_canStartWithout = false;
    m_heldIds[0] = m_heldIds[1] = -1;
    // The henchmen and their in-party plot labels, read now (the screen object isn't read after it closes).
    m_idents = ReadIdents(gui);
    int outfits = 0;
    for (const Ident& i : m_idents) if (i.hasAppearance) ++outfits;
    Log("MissionIntro: host squad selection with players connected; waiting for the chapter save to go out (" +
        std::to_string(m_idents.size()) + " henchmen on the screen, " + std::to_string(outfits) + " with an outfit label)");
}

void MissionIntro::HandleReady(uint8_t slot, const IntroReadyPacket& p) {
    if (slot == 0 || slot >= kMaxPlayers) return;
    m_progress[slot] = p.progress;
    m_reported[slot] = true;
    Log("MissionIntro: Player " + std::to_string(slot + 1) + " " + ProgressName(p.progress));
}

// v0.18.2: every connected client is at its squad screen, or has given up (it joins after the intro). A client that
// never answered keeps the hold ("Start without them" lets the host go on).
bool MissionIntro::EveryoneReady(std::string* who) const {
    NetManager& net = NetManager::Get();
    bool all = true;
    for (uint8_t s = 1; s < kMaxPlayers; ++s) {
        if (!net.IsSlotReady(s)) continue;
        const bool ready = m_reported[s] && (m_progress[s] >= IntroProgress::AtSquadScreen || m_progress[s] == IntroProgress::GaveUp);
        all = all && ready;
        if (who) *who += (who->empty() ? "" : ", ") + SquadManager::Get().PlayerName(s) + " " +
                         (m_reported[s] ? ProgressName(m_progress[s]) : "not answering yet");
    }
    return all;
}

bool MissionIntro::OnFinalizeParty(UObject* gui, Parms::FinalizeParty& p) {
    NetManager& net = NetManager::Get();
    if (!p.bAPressed) return true;
    if (net.IsHost()) {
        if (m_host != HostState::Holding || gui != m_hostGui) return true;
        std::string who;
        if (m_startWithout || EveryoneReady(&who)) { m_held = false; return true; }   // the launch goes ahead
        auto& party = Field<TArray<int32_t>>(gui, TeamSelect_Party);
        m_heldIds[0] = (party.Data && party.Count > 0) ? party.Data[0] : -1;
        m_heldIds[1] = (party.Data && party.Count > 1) ? party.Data[1] : -1;
        if (!m_held) m_heldSinceMs = EngineBridge::NowMs();
        m_held = true;
        p.bAPressed = 0;                  // the game's own Cancel (ASCancelConfirmation): the screen stays usable
        Log("MissionIntro: held the host's squad [" + IdentName(m_heldIds[0]) + " " + IdentName(m_heldIds[1]) +
            "] until every player is at squad selection (" + who + "); the confirm box was answered with Cancel");
        return true;
    }
    if (net.IsClient() && (m_client != ClientState::Idle || (m_inMap == InMap::Selection && !m_inMapLeft))) {   // v0.21.250: in a map too
        p.bAPressed = 0;
        Log("MissionIntro: our own squad confirm was refused (the host picks the squad for the intro)");
        GameState::Get().SetStatus("The host picks the squad; yours follows it when the host launches.");
    }
    return true;
}

bool MissionIntro::OnSelectAppearance(UObject* gui, const Parms::ExSelectAppearance& p) {
    (void)gui;
    if (!NetManager::Get().IsClient() || (m_client == ClientState::Idle && (m_inMap != InMap::Selection || m_inMapLeft))) return true;
    const double now = EngineBridge::NowMs();
    if (now - m_refuseNoteMs > 3000.0) {
        m_refuseNoteMs = now;
        Log("MissionIntro: our outfit change (henchman " + std::to_string(p.HenchId) + ", outfit " + std::to_string(p.AppearanceId) +
            ") dropped; the host's outfits come with its launch");
    }
    return false;
}

void MissionIntro::StartWithout() {
    if (!NetManager::Get().IsHost() || m_host != HostState::Holding) return;
    m_startWithout = true;
    std::string who;
    EveryoneReady(&who);
    Log("MissionIntro: the host starts without waiting (" + who + ")" + (m_held ? "" : "; its next confirm launches"));
}

void MissionIntro::ProbeIntro(const std::string& args) {
    std::istringstream in(args);
    std::string cmd, opt;
    in >> cmd >> opt;
    cmd = Lower(cmd);
    NetManager& net = NetManager::Get();
    auto status = [&]() {
        const char* hs = m_host == HostState::Idle ? "idle" : m_host == HostState::WaitSave ? "waiting for a save" :
                         m_host == HostState::Holding ? "holding" : "launched";
        std::string line = "MissionIntro: intro status: " + std::string(net.IsHost() ? "host" : net.IsClient() ? "client" : "no session") +
                           ", host state " + hs + ", squad " + (m_held ? "held [" + IdentName(m_heldIds[0]) + " " + IdentName(m_heldIds[1]) + "]" : std::string("not held"));
        if (m_held && m_heldSinceMs > 0) line += " for " + std::to_string(static_cast<int>((EngineBridge::NowMs() - m_heldSinceMs) / 1000.0)) + " s";
        line += std::string(", start without them ") + (m_canStartWithout ? "offered" : "not offered") + (m_startWithout ? " (pressed)" : "");
        for (uint8_t s = 1; s < kMaxPlayers; ++s) {
            if (!net.IsSlotReady(s)) continue;
            line += "; slot " + std::to_string(s + 1) + ": " + (m_reported[s] ? ProgressName(m_progress[s]) : "no report yet");
        }
        if (net.IsClient()) line += "; client intro " + std::string(ClientIntroBusy() ? "busy" : "idle") + (m_cover ? ", squad screen covered" : "");
        Log(line);
    };
    if (cmd.empty() || cmd == "status") { status(); return; }
    if (cmd == "startwithout") {
        if (!net.IsHost()) { Log("MissionIntro: intro startwithout: host only"); return; }
        if (!m_canStartWithout && Lower(opt) != "force") {
            Log("MissionIntro: intro startwithout: the button isn't offered yet (held 30 s first; 'force' skips this)");
            status();
            return;
        }
        if (m_host != HostState::Holding) { Log("MissionIntro: intro startwithout: not holding, nothing to start"); status(); return; }
        StartWithout();                          // the overlay button's own call
        return;
    }
    Log("MissionIntro: intro status | intro startwithout [force]");
}

void MissionIntro::ReleaseHeld(const char* why) {
    EngineBridge& eb = EngineBridge::Get();
    m_held = false;
    if (!m_hostGui || !eb.IsLiveObject(m_hostGui) || eb.IsPendingKill(m_hostGui)) return;
    auto& party = Field<TArray<int32_t>>(m_hostGui, TeamSelect_Party);
    if (party.Data && party.Max >= 2 && m_heldIds[0] >= 0) {   // the pick we held (Flash may have changed Party since)
        party.Data[0] = m_heldIds[0];
        party.Data[1] = m_heldIds[1];
        party.Count = m_heldIds[1] >= 0 ? 2 : 1;
    }
    Parms::FinalizeParty f{ 1u, 0 };
    const bool ok = eb.Call(m_hostGui, "FinalizeParty", "SFXGUI_TeamSelect", &f);
    Log("MissionIntro: released the held squad [" + IdentName(m_heldIds[0]) + " " + IdentName(m_heldIds[1]) + "] (" + why +
        "): FinalizeParty " + (ok ? "called" : "FAILED"));
}

void MissionIntro::HostIntroTick(double now) {
    NetManager& net = NetManager::Get();
    EngineBridge& eb = EngineBridge::Get();
    if (m_host == HostState::Idle) { if (net.IsHost()) m_line.clear(); return; }
    if (!net.IsHost()) { m_host = HostState::Idle; return; }
    const bool worldChanged = eb.WorldEpoch() != m_hostEpoch;
    if (m_host == HostState::WaitSave) {
        const std::wstring path = SaveSync::Get().LastAnnouncedPath();
        std::string p(path.begin(), path.end());
        const bool fresh = SaveSync::Get().LastAnnouncedMs() >= m_hostSinceMs - 8000.0;
        if (fresh && Lower(p).find("chaptersave") != std::string::npos) {
            const size_t s1 = p.find_last_of("\\/");
            const size_t s0 = (s1 == std::string::npos || s1 == 0) ? std::string::npos : p.find_last_of("\\/", s1 - 1);
            IntroStatePacket pk{};
            pk.phase = IntroPhase::SquadScreen;
            if (s1 != std::string::npos && s0 != std::string::npos) CopyToField(pk.careerFolder, p.substr(s0 + 1, s1 - s0 - 1));
            CopyToField(pk.saveFileName, s1 == std::string::npos ? p : p.substr(s1 + 1));
            net.Broadcast(CH_LOBBY, pk, true);
            m_host = HostState::Holding;
            m_hostSinceMs = now;
            Log("MissionIntro: clients load " + SafeString(pk.careerFolder) + "/" + SafeString(pk.saveFileName) +
                " to play the intro; the host's squad confirm waits for them (hard hold, v0.18.2)");
            return;
        }
        if (worldChanged || now - m_hostSinceMs > 12000.0) {
            Log("MissionIntro: no chapter save went out within 12 s; clients join after the intro as before");
            m_host = HostState::Idle;
            m_line.clear();
        }
        return;
    }
    if (m_host == HostState::Holding) {
        const bool closed = worldChanged || eb.CurrentGameMode() != 9 || eb.IsPendingKill(m_hostGui) ||
                            (Field<uint32_t>(m_hostGui, TeamSelect_Flags358) & TeamSelect_bIsFinished);
        if (!closed) {
            // v0.18.2 (P8): the hard hold. The HUD line: every connected client's progress and what the host's confirm does.
            std::string who;
            const bool allReady = EveryoneReady(&who);
            const int secs = static_cast<int>((now - m_hostSinceMs) / 1000.0);
            m_canStartWithout = !allReady && !m_startWithout && secs >= 30;
            if (m_held && (allReady || m_startWithout)) {
                ReleaseHeld(allReady ? "every player is at squad selection" : "the host started without them");
                m_line = "Launching your squad...";
                return;
            }
            const std::string squad = m_held ? "Your squad (" + IdentName(m_heldIds[0]) + ", " + IdentName(m_heldIds[1]) + ") " : std::string();
            m_line = allReady ? std::string("Everyone is at squad selection: confirm your squad.")
                   : m_startWithout ? "Not waiting (" + who + "): confirm your squad; late players join after the intro."
                   : m_held ? squad + "launches when every player is at squad selection: " + who + " (" + std::to_string(secs) + " s)."
                            : "Players are joining your squad selection: " + who + " (" + std::to_string(secs) + " s). Your confirm waits for them.";
            if (m_canStartWithout) m_line += " Not waiting: overlay (F11) -> Squad -> Start without them.";
            return;
        }
        m_canStartWithout = false;
        m_held = false;
        const int mode = eb.CurrentGameMode();
        if (worldChanged || mode == 8) {
            IntroStatePacket pk{};
            pk.phase = IntroPhase::Launch;
            int n = 0;
            if (UObject* gv = worldChanged ? nullptr : PlotTable()) {
                for (const Ident& id : m_idents) {
                    Parms::PlotGetBoolByName q{ id.inParty, 0 };
                    if (n >= 2 || !eb.Call(gv, "GetBoolByName", "BioGlobalVariableTable", &q) || !q.ReturnValue) continue;
                    CopyToField(pk.party[n], eb.FNameToString(id.tag));
                    if (id.hasAppearance) {   // v0.18.2 (P8): the outfit the host chose (Cycle Appearances)
                        Parms::PlotGetIntByName a{ id.appearance, 0 };
                        if (eb.Call(gv, "GetIntByName", "BioGlobalVariableTable", &a)) pk.appearance[n] = a.ReturnValue;
                        // v0.18.5 (WORKLIST_2026-10-20c S4): a co-op player's own choice for its squadmate wins
                        int chosen = 0;
                        std::string who;
                        const std::string tag = eb.FNameToString(id.tag);
                        if (SquadMenu::Get().HostOutfitFor(tag, chosen, who) && chosen != pk.appearance[n]) {
                            Log("MissionIntro: the host's squad screen set " + tag + "'s outfit to " + std::to_string(pk.appearance[n]) + "; " + who +
                                " chose " + std::to_string(chosen) + " for the squadmate it plays: that one stays");
                            Parms::PlotSetIntByName back{ id.appearance, chosen };
                            eb.Call(gv, "SetIntByName", "BioGlobalVariableTable", &back);
                            pk.appearance[n] = chosen;
                        }
                    }
                    ++n;
                }
            }
            net.Broadcast(CH_LOBBY, pk, true);
            Log("MissionIntro: host confirmed its squad [" + SafeString(pk.party[0]) + " " + SafeString(pk.party[1]) + "] (outfits " +
                std::to_string(pk.appearance[0]) + ", " + std::to_string(pk.appearance[1]) + "; game mode " +
                std::to_string(mode) + "); clients at their squad screen launch with it");
            m_host = HostState::Launched;
            m_hostSinceMs = now;
            m_line.clear();
        } else {
            IntroStatePacket pk{};
            pk.phase = IntroPhase::Off;
            net.Broadcast(CH_LOBBY, pk, true);
            Log("MissionIntro: the squad screen closed without a launch (game mode " + std::to_string(mode) + "); told the clients");
            m_host = HostState::Idle;
            m_line.clear();
        }
        return;
    }
    if (m_host == HostState::Launched && (worldChanged || now - m_hostSinceMs > 120000.0)) {
        m_host = HostState::Idle;
        if (worldChanged) BeginArrivalHold(now);   // v0.21.203
    }
}

std::string MissionIntro::ArrivalWaitsFor() const {
    std::string who;
    for (uint8_t s = 1; s < kMaxPlayers; ++s)
        if (NetManager::Get().IsSlotReady(s) && m_reported[s] && m_progress[s] == IntroProgress::Launched)
            who += (who.empty() ? "" : ", ") + SquadManager::Get().PlayerName(s);
    return who;
}

void MissionIntro::BeginArrivalHold(double now) {
    EngineBridge& eb = EngineBridge::Get();
    const std::string who = ArrivalWaitsFor();
    if (!eb.InMission() || who.empty()) {
        Log("MissionIntro: no wait at the start of " + eb.MapName() + " (" + (who.empty() ? "nobody who launched with us is still loading" : "not a mission") + ")");
        return;
    }
    m_arrivalSinceMs = now;
    m_arrivalEpoch = eb.WorldEpoch();
    Log("MissionIntro: " + eb.MapName() + " waits at its first frame for " + who + " (" + std::to_string(static_cast<int>(kArrivalHoldMs / 1000)) +
        " s at most); black screen " + (WorldSync::Get().BlackScreenShown() ? "up" : "down"));
}

void MissionIntro::ArrivalHoldTick(double now) {
    if (m_arrivalSinceMs <= 0) return;
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    UObject* wi = eb.WorldInfo();
    if (eb.WorldEpoch() != m_arrivalEpoch || !wi) { m_arrivalSinceMs = 0; return; }   // that world is gone, its flag with it
    uint32_t& flags = Field<uint32_t>(wi, WorldInfo_Flags7C0);
    const std::string who = net.IsHost() ? ArrivalWaitsFor() : std::string();
    const double held = now - m_arrivalSinceMs;
    if (who.empty() || held >= kArrivalHoldMs) {
        flags &= ~WorldInfo_bPlayersOnly;
        m_arrivalSinceMs = 0;
        m_line.clear();
        Log("MissionIntro: the mission starts after " + std::to_string(static_cast<int>(held)) + " ms (" +
            (who.empty() ? "nobody is still loading" : "the limit; still loading: " + who) + "); black screen " +
            (WorldSync::Get().BlackScreenShown() ? "up" : "down"));
        return;
    }
    flags |= WorldInfo_bPlayersOnly;           // every tick: a new GRI makes KeepWorldRunning release it
    m_line = "Waiting for " + who + " to finish loading...";
}

void MissionIntro::SendProgress(uint8_t progress) {
    IntroReadyPacket p{};
    p.progress = progress;
    NetManager::Get().SendToHost(CH_LOBBY, p, true);
}

void MissionIntro::ClientGiveUp(const std::string& why) {
    Log("MissionIntro: no intro for us (" + why + "); following after the intro as before");
    m_client = ClientState::Idle;
    m_haveParty = false;
    m_line.clear();
    SendProgress(IntroProgress::GaveUp);
    GameState::Get().SetStatus("Mission intro: " + why + ". You join after the host's intro.");
    WorldSync::Get().ResumeMapFollow();
}

void MissionIntro::HandleState(const IntroStatePacket& p) {
    if (p.phase == IntroPhase::SquadScreen) {
        if (m_client != ClientState::Idle) return;
        const std::string career = SafeString(p.careerFolder), file = SafeString(p.saveFileName);
        m_client = ClientState::Loading;
        m_clientSinceMs = EngineBridge::NowMs();
        m_clientEpoch = EngineBridge::Get().WorldEpoch();
        m_settledOnShipSinceMs = 0;
        m_haveParty = false;
        m_line = "Loading the host's chapter save to play the mission intro...";
        Log("MissionIntro: the host is at squad selection; loading " + career + "/" + file + " for the intro");
        SendProgress(IntroProgress::Loading);
        SaveSync::Get().LoadHostFile(career, file, "the mission intro");
    } else if (p.phase == IntroPhase::Launch) {
        m_party[0] = SafeString(p.party[0]);
        m_party[1] = SafeString(p.party[1]);
        m_partyApp[0] = p.appearance[0];          // v0.18.2 (protocol 433)
        m_partyApp[1] = p.appearance[1];
        m_haveParty = true;
        Log("MissionIntro: the host confirmed [" + m_party[0] + " " + m_party[1] + "] (outfits " + std::to_string(m_partyApp[0]) + ", " +
            std::to_string(m_partyApp[1]) + ")" +
            (m_client == ClientState::Idle ? std::string(" (we aren't in the intro)") : std::string()));
        if (m_client != ClientState::Idle && m_party[0].empty() && m_party[1].empty()) ClientGiveUp("the host's squad didn't come through");
    } else if (m_client != ClientState::Idle) {
        Log("MissionIntro: the host left squad selection");
        m_client = ClientState::Idle;
        m_haveParty = false;
        m_line.clear();
        GameState::Get().SetStatus("The host left squad selection.");
    }
}

// v0.18.2 (P8): the host's outfit for each of its squadmates, set here before we pick (as ExSelectAppearance would).
void MissionIntro::ApplyHostOutfits(UObject* gui) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* gv = PlotTable();
    if (!gv) return;
    const std::vector<Ident> ids = ReadIdents(gui);
    std::string done;
    for (int i = 0; i < 2; ++i) {
        if (m_party[i].empty() || m_partyApp[i] == kNoAppearance) continue;
        for (const Ident& id : ids) {
            if (!id.hasAppearance || Lower(eb.FNameToString(id.tag)) != Lower(m_party[i])) continue;
            Parms::PlotSetIntByName s{ id.appearance, m_partyApp[i] };
            const bool ok = eb.Call(gv, "SetIntByName", "BioGlobalVariableTable", &s);
            done += " " + m_party[i] + "=" + std::to_string(m_partyApp[i]) + (ok ? "" : " (FAILED)");
            break;
        }
    }
    if (!done.empty()) Log("MissionIntro: the host's outfits set here:" + done);
}

void MissionIntro::ClientIntroTick(double now) {
    m_cover = false;
    if (m_client == ClientState::Idle) return;
    NetManager& net = NetManager::Get();
    EngineBridge& eb = EngineBridge::Get();
    if (!net.IsClient()) { m_client = ClientState::Idle; m_line.clear(); return; }
    // v0.18.2 (P8): our squad screen (and the outfit picker on it) is covered while the host picks.
    // v0.18.4 (S7): only the squad screen (the weapon screen covers itself in LoadoutTick); another screen the launch opens
    // stays visible (the squad record sat under this panel and the launch waited for it).
    // v0.21.20 (ME3 demo 30 Nov, item 1: the game's squad screen showed 3.5 s before the cover, which came only once our world
    // settled; item 6: the main menu showed on the way): covered from the host's squad screen on, the load and main menu too
    m_cover = m_client == ClientState::AtScreen || m_client == ClientState::Loading;
    if (m_client == ClientState::Loading) {
        if (now - m_clientSinceMs > 150000.0) { ClientGiveUp("the chapter save took too long"); return; }
        if (eb.WorldEpoch() == m_clientEpoch || !eb.InGame() || !eb.WorldSettled() || !IsShipMap(eb.MapName())) return;
        if (m_settledOnShipSinceMs <= 0) m_settledOnShipSinceMs = now;
        if (now >= m_nextScreenCheckMs && eb.CurrentGameMode() == 9) {
            m_nextScreenCheckMs = now + 1000.0;
            if (FindTeamSelect()) {
                m_client = ClientState::AtScreen;
                m_clientSinceMs = now;
                SendProgress(IntroProgress::AtSquadScreen);
                Log("MissionIntro: at our squad selection; waiting for the host's squad");
                return;
            }
        }
        if (now - m_settledOnShipSinceMs > 25000.0) ClientGiveUp("the chapter save didn't open squad selection here");
        return;
    }
    if (m_client == ClientState::AtScreen) {
        // v0.18.74 (user decision 6 Nov, O7): the squad menu works here, so the squadmate's points can be spent before the launch
        m_line = m_haveParty ? "Launching with the host's squad..."
                             : "At squad selection: waiting for the host to confirm the squad. " + KeyName(GameState::Get().Settings().keySquadMenu.load()) +
                                   ": your squadmate's abilities (talent points go through the host).";
        if (now - m_clientSinceMs > 300000.0) { ClientGiveUp("the host didn't confirm within 5 minutes"); return; }
        if (!m_haveParty) return;
        UObject* gui = FindTeamSelect();
        if (!gui) { ClientGiveUp("our squad screen closed"); return; }
        SaveSync::Get().ExpectWorldChange("mission intro: launching with the host's squad");
        ApplyHostOutfits(gui);
        if (!Pick(gui, m_party[0], m_party[1])) { ClientGiveUp("the host's squad isn't on our squad screen"); return; }
        m_client = ClientState::Launching;
        m_clientSinceMs = now;
        m_launchStallLogged = false;            // v0.18.4 (S7)
        m_clientEpoch = eb.WorldEpoch();
        SendProgress(IntroProgress::Launched);
        ArmLoadoutWatch(now, 240000.0, "launching through the intro");   // v0.18.3 (P9)
        return;
    }
    // Launching: done once we are in the mission.
    m_line = "Loading the mission (your own intro plays)...";
    LaunchTick(now);                             // v0.18.4 (S7)
    if (eb.WorldEpoch() != m_clientEpoch && eb.InMission()) {
        ArmLoadoutWatch(now, 180000.0, "in the mission through the intro");   // v0.18.3 (P9): the mission's start opens it
        Log("MissionIntro: in " + eb.MapName() + " through the intro");
        SendProgress(IntroProgress::InMission);   // v0.21.203 (S4): the host's mission may wait for this
        m_client = ClientState::Idle;
        m_haveParty = false;
        m_line.clear();
    } else if (now - m_clientSinceMs > 150000.0) {
        LogWaitingOps("giving up on the launch");   // v0.18.4 (S7)
        ClientGiveUp("the mission didn't load");
    }
}
// ===========================================================================
// v0.18.3 (P9, Cowork 2026-10-19 20:35): the pre-mission weapon loadout screen on a client in the intro. Mission Kismet
// opens SFXGUI_WeaponSelection (SFXSeqAct_LaunchWeaponSelection, a latent action that ends once the movie is closed);
// Launch pauses the game and hides the player pawn. We cover it and, once its data is loaded (LoadoutLoaded, set by
// OnWeaponUIDataLoaded), close it through its own Exit(): the loadout stays as it was, the pawn is shown, OnClose
// restores the pause state. The host's screen is unchanged.
// ===========================================================================
// v0.18.4 (S7): while we launch, the squad record the chain may open is closed the game's way, and a launch with no world
// change 20 s after the weapon screen closed logs which latent Kismet ops are still waiting (once).
void MissionIntro::LaunchTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (eb.WorldEpoch() != m_clientEpoch) return;
    if (now >= m_nextRecordCheckMs) {
        m_nextRecordCheckMs = now + 1000.0;
        UClass* cls = eb.FindClass("SFXGUI_SquadRecord");
        TArray<UObject*>* objs = eb.GObjects();
        std::vector<UObject*> records;   // v0.21.196: the scripts run after the pass (ClassScan's rule)
        ClassScan is(cls);
        for (int32_t i = 0; cls && objs && objs->Data && i < objs->Count; ++i) {
            UObject* o = objs->Data[i];
            if (o && is.Is(o) && !eb.IsPendingKill(o) && strncmp(eb.Name(o), "Default__", 9) != 0) records.push_back(o);
        }
        for (UObject* o : records) {
            if (!eb.IsLiveObject(o) || eb.IsPendingKill(o) || !eb.IsA(o, cls)) continue;
            Parms::BoolReturn open{ 0 };
            if (!eb.Call(o, "IsOpen", "SFXGUIMovie", &open) || !open.ReturnValue) continue;
            const bool called = eb.Call(o, "ExShutdownRecord", "SFXGUI_SquadRecord", nullptr);
            Log("MissionIntro: the launch opened the squad record here (a squad member can spend talent points in our game); " +
                std::string(called ? "closed through ExShutdownRecord" : "ExShutdownRecord FAILED") + " (ranks go through the host: Squad in the overlay)");
            GameState::Get().SetStatus("Skipped the squad record: spend talent points through the host (overlay: Squad).");
        }
    }
    if (!m_launchStallLogged && now - m_clientSinceMs > 20000.0 && !m_loadoutGui && m_loadoutClosedMs == 0) {
        m_launchStallLogged = true;
        LogWaitingOps("20 s into our launch and no mission yet");
    }
}

void MissionIntro::LogWaitingOps(const char* why) {
    EngineBridge& eb = EngineBridge::Get();
    UClass* seqCls = eb.FindClass("Sequence");
    TArray<UObject*>* objs = eb.GObjects();
    std::string list;
    int n = 0;
    for (int32_t i = 0; seqCls && objs && objs->Data && i < objs->Count && n < 24; ++i) {
        UObject* s = objs->Data[i];
        if (!s || !eb.IsA(s, seqCls) || eb.IsPendingKill(s) || strncmp(eb.Name(s), "Default__", 9) == 0) continue;
        auto& active = Field<TArray<UObject*>>(s, Sequence_ActiveSequenceOps);
        for (int k = 0; active.Data && k < std::min(active.Count, 32) && n < 24; ++k) {
            UObject* op = active.Data[k];
            if (!op || !eb.IsLiveObject(op) || eb.IsA(op, seqCls)) continue;
            list += "\n    " + eb.FullPath(op, 12) + " (" + eb.Name(eb.ClassOf(op)) + ")";
            ++n;
        }
    }
    Log(std::string("MissionIntro: ") + why + "; latent Kismet ops still waiting (" + std::to_string(n) + "):" + (list.empty() ? std::string(" none") : list) +
        "; game mode " + std::to_string(eb.CurrentGameMode()));
}

void MissionIntro::ArmLoadoutWatch(double now, double forMs, const char* why) {
    m_loadoutWatchUntilMs = std::max(m_loadoutWatchUntilMs, now + forMs);
    Log(std::string("MissionIntro: watching for the weapon loadout screen (") + why + ", " + std::to_string(static_cast<int>(forMs / 1000.0)) + " s)");
}

// ===========================================================================
// v0.21.250 (E188-1, me3-qa 000188): a squad selection inside a map. Our own Kismet opens the same three screens as the host's
// (REF_SelectAndLoadHenchmen: selection, SFXSeqAct_LaunchWeaponSelection, SFXSeqAct_ShowCharacterRecordGUI), each a latent op that waits
// until its screen closes. The host's picks reach us as plot bools; ours only have to close, not before the host's.
// ===========================================================================
UObject* MissionIntro::FindOpenScreen(const char* cls, const char* cls2) {
    EngineBridge& eb = EngineBridge::Get();
    TArray<UObject*>* objs = eb.GObjects();
    UClass* a = eb.FindClass(cls);
    UClass* b = cls2 ? eb.FindClass(cls2) : nullptr;
    if (!objs || !objs->Data || (!a && !b)) return nullptr;
    std::vector<UObject*> found;                 // the scripts run after the pass (ClassScan's rule)
    ClassScan isA(a), isB(b);
    for (int32_t i = 0; i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (o && ((a && isA.Is(o)) || (b && isB.Is(o))) && !eb.IsPendingKill(o) && strncmp(eb.Name(o), "Default__", 9) != 0) found.push_back(o);
    }
    for (UObject* o : found) {
        Parms::BoolReturn open{ 0 };
        if (eb.IsLiveObject(o) && !eb.IsPendingKill(o) && eb.Call(o, "IsOpen", "SFXGUIMovie", &open) && open.ReturnValue) return o;
    }
    return nullptr;
}

void MissionIntro::EndInMap(const char* why) {
    if (m_inMap == InMap::None) return;
    Log(std::string("MissionIntro: the squad selection in this map is over here (") + why + ")");
    m_inMap = InMap::None;
    m_inMapGui = nullptr;
    if (m_client == ClientState::Idle) m_line.clear();
}

// v0.21.252 (E188-1, me3-qa 000191): the sequence's own loading movie stays up when its chain ends early here
void MissionIntro::InMapMovieTick(double now) {
    if (now < m_inMapMovieNextMs || m_inMapMovieTries >= 3) return;
    m_inMapMovieNextMs = now + 500.0;
    EngineBridge& eb = EngineBridge::Get();
    UObject* engine = eb.SfxEngine();
    UObject* lmm = engine ? Field<UObject*>(engine, SFXEngine_LoadMovieManager) : nullptr;
    Parms::BoolReturn playing{ 0 };
    if (!lmm || !eb.IsLiveObject(lmm) || !eb.IsA(lmm, "SFXLoadMovieManager") ||
        !eb.Call(lmm, "IsLoadingMoviePlaying", "SFXLoadMovieManager", &playing) || !playing.ReturnValue) {
        if (m_inMapMovieMs > 0) Log("MissionIntro: the loading movie ended after " + std::to_string(static_cast<int>(now - m_inMapMovieMs)) + " ms");
        m_inMapMovieMs = 0;
        return;
    }
    if (m_inMapMovieMs <= 0) { m_inMapMovieMs = now; Log("MissionIntro: a loading movie plays in the squad selection of this map"); }
    // the chain stops its movie before it opens the loadout (000192: the loadout opened and the picture stayed): past that nothing needs it
    if (!eb.StreamingPendingLevel().empty()) return;
    if (m_inMapPastLoad ? now - m_inMapMovieMs < 1500.0 : now - m_inMapMovieMs < 6000.0 || now - m_hostMenuMs < 6000.0) return;
    ++m_inMapMovieTries;
    Parms::StopLoadingMovie p{ 0, 0 };
    const bool called = eb.Call(lmm, "StopLoadingMovie", "SFXLoadMovieManager", &p);
    Log("MissionIntro: the loading movie still plays " + std::to_string(static_cast<int>((now - m_inMapMovieMs) / 1000.0)) +
        " s on, " + (m_inMapPastLoad ? "our loadout has opened" : "the host is past his menus") + " and no level of ours is pending; StopLoadingMovie " + (called ? "called" : "FAILED") + " (returned " +
        std::to_string(p.ReturnValue ? 1 : 0) + ", try " + std::to_string(m_inMapMovieTries) + ")");
    m_inMapMovieNextMs = now + 2000.0;
}

void MissionIntro::InMapTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (!NetManager::Get().IsClient() || m_client != ClientState::Idle || !eb.InGame() || !eb.InMission() ||
        (m_inMap != InMap::None && eb.WorldEpoch() != m_inMapEpoch)) {
        EndInMap("a new world, or no mission");
        return;
    }
    int32_t host[3] = { 0, 0, 0 };
    if (StateNet::PeerValue(kSlotHost, "mode.player1", StateNet::Field::Mode, host) && (host[0] == static_cast<int32_t>(StuckWatch::Kind::Menu) || host[0] == static_cast<int32_t>(StuckWatch::Kind::Loading))) m_hostMenuMs = now;   // v0.21.252: a load too
    // v0.21.252 (me3-qa 000192: our loadout closed 4.9 s before the host's): a scene's cinematic flag hides the menu in mode.player1
    if (StateNet::PeerValue(kSlotHost, "gui.player1", StateNet::Field::Mode, host) && host[0] == 9) m_hostMenuMs = now;
    const bool gui = eb.CurrentGameMode() == 9;
    if (m_inMap == InMap::None) {
        if (!gui || now < m_inMapNextMs) return;
        m_inMapNextMs = now + 1000.0;
        UObject* o = FindOpenScreen("SFXGUI_TeamSelect");
        if (!o) return;
        m_inMap = InMap::Selection;
        m_inMapEpoch = eb.WorldEpoch();
        m_inMapGui = o;
        m_inMapSinceMs = m_inMapGuiMs = now;
        m_inMapHostOn = m_inMapLeft = false;
        m_inMapMovieMs = m_inMapMovieNextMs = 0;     // v0.21.252
        m_inMapMovieTries = 0;
        m_inMapPastLoad = false;
        m_inMapTries = 0;
        m_inMapTryMs = 0;
        m_loadoutGui = m_loadoutOp = nullptr;    // LoadoutTick stands back
        m_loadoutClosedMs = 0;
        Log("MissionIntro: a squad selection opened in " + eb.MapName() + " (" + eb.NameWithNumber(o) + "); the host picks, ours is covered until his closes");
    }
    if (m_inMap == InMap::After) InMapMovieTick(now);   // v0.21.252
    // The screen we watch: still open?
    if (m_inMapGui) {
        Parms::BoolReturn open{ 0 };
        const bool live = eb.IsLiveObject(m_inMapGui) && !eb.IsPendingKill(m_inMapGui) && eb.IsA(m_inMapGui, "SFXGUIMovie");
        if (!live || !eb.Call(m_inMapGui, "IsOpen", "SFXGUIMovie", &open) || !open.ReturnValue) {
            const bool record = live && eb.IsA(m_inMapGui, "SFXGUI_SquadRecord");
            Log(std::string("MissionIntro: our ") + (m_inMap == InMap::Selection ? "squad selection" : record ? "squad record" : "weapon loadout") + " closed after " +
                std::to_string(static_cast<int>(now - m_inMapGuiMs)) + " ms" + (m_inMapTries ? "" : " (not by us)"));
            m_inMapGui = nullptr;
            m_inMap = InMap::After;
            m_inMapSinceMs = now;
            m_inMapNextMs = now + 250.0;
            m_inMapTries = 0;
            m_inMapTryMs = 0;
            m_inMapLeft = false;
            if (record) { EndInMap("the squad record closed"); return; }
        }
    }
    if (!m_inMapGui) {                           // after the selection: the loadout, then the record
        m_line.clear();
        if (now - std::max(m_inMapSinceMs, m_hostMenuMs) > 60000.0) { EndInMap("no other screen in 60 s"); return; }   // v0.21.252: from the host's last menu
        if (!gui || now < m_inMapNextMs) return;
        m_inMapNextMs = now + 1000.0;
        m_inMapGui = FindOpenScreen("SFXGUI_WeaponSelection", "SFXGUI_SquadRecord");
        if (!m_inMapGui) return;
        m_inMapPastLoad = true;                  // v0.21.252
        Log("MissionIntro: our " + eb.NameWithNumber(m_inMapGui) + " opened");
        m_inMapGuiMs = now;
    }
    if (m_inMapLeft) { m_line.clear(); return; }
    m_cover = true;
    bool close = false;
    const char* fn = "ExitScreen";
    const char* cls = "SFXGUI_TeamSelect";
    if (m_inMap == InMap::Selection) {
        const bool on = WorldSync::Get().StreamStateOn("stream_henchselect");
        m_inMapHostOn = m_inMapHostOn || on;
        close = !on && (m_inMapHostOn || now - m_inMapGuiMs > 3000.0);
        m_line = "The host picks the squad...";
    } else {
        const bool record = eb.IsA(m_inMapGui, "SFXGUI_SquadRecord");
        // the host's own screen can open some seconds after ours: a loadout stays 4 s at least; then until he has been in no menu for 1.5 s
        close = now - m_inMapGuiMs > (record ? 1000.0 : 4000.0) && now - m_hostMenuMs > 1500.0 &&
                (record || (Field<uint32_t>(m_inMapGui, WeaponSelection_Flags40C) & WeaponSelection_bLoadoutLoaded) != 0);
        fn = record ? "ExShutdownRecord" : "Exit";
        cls = record ? "SFXGUI_SquadRecord" : "SFXGUI_WeaponSelection";
        m_line = "Waiting for the host's menus (your squadmate's gear and points: Squad in the overlay)...";
    }
    if (!close || now < m_inMapTryMs) return;
    if (m_inMapTries >= 4) {
        m_inMapLeft = true;
        m_cover = false;
        m_line.clear();
        Log(std::string("MissionIntro: ") + cls + " didn't close after 4 calls; left to the player");
        return;
    }
    ++m_inMapTries;
    m_inMapTryMs = now + 2000.0;
    const bool called = eb.Call(m_inMapGui, fn, cls, nullptr);
    Log(std::string("MissionIntro: the host is past it: ") + cls + "." + fn + (called ? " called" : " FAILED") + " (try " + std::to_string(m_inMapTries) + ")");
}

void MissionIntro::LoadoutTick(double now) {
    NetManager& net = NetManager::Get();
    EngineBridge& eb = EngineBridge::Get();
    if (!net.IsClient()) { m_loadoutWatchUntilMs = 0; m_loadoutGui = m_loadoutOp = nullptr; m_loadoutClosedMs = 0; return; }
    if (m_inMap != InMap::None) return;          // v0.21.250: InMapTick has the screens
    // v0.18.34 (WORKLIST_2026-10-31 H2, a client crash 0.3 s after arriving on Tuchanka through the launch): the weapon
    // screen closed, and in the 1 s wait below the map changed; m_loadoutOp's address then held another object (its
    // "ParentSequence" read 1.0f). IsLiveObject passes a reused address, so the pointers go with their world, and the op
    // is checked for its class before its fields are read.
    if ((m_loadoutGui || m_loadoutOp || m_loadoutClosedMs > 0) && eb.WorldEpoch() != m_loadoutEpoch) {
        Log("MissionIntro: a new world while we watched the weapon loadout screen; forgetting it");
        m_loadoutGui = m_loadoutOp = nullptr;
        m_loadoutClosedMs = 0;
        if (m_client == ClientState::Idle) m_line.clear();
        return;
    }
    if (m_loadoutClosedMs > 0) {                 // a second after the close: did the game come back?
        if (now - m_loadoutClosedMs < 1000.0) return;
        m_loadoutClosedMs = 0;
        UObject* wi = eb.WorldInfo();
        const bool paused = wi && (Field<uint32_t>(wi, WorldInfo_Flags7C0) & WorldInfo_bPlayersOnly) != 0;
        APawn* me = eb.PlayerPawn();
        const bool hidden = me && (Field<uint32_t>(me, Actor_Flags25C) & Actor_bHidden) != 0;
        std::string op = "its Kismet op unknown";
        if (m_loadoutOp && eb.IsLiveObject(m_loadoutOp) && !eb.IsPendingKill(m_loadoutOp) &&
            eb.IsA(m_loadoutOp, "SFXSeqAct_LaunchWeaponSelection")) {
            bool running = false;
            if (UObject* seq = Field<UObject*>(m_loadoutOp, SeqObj_ParentSequence)) {
                auto& active = Field<TArray<UObject*>>(seq, Sequence_ActiveSequenceOps);
                for (int i = 0; active.Data && i < std::min(active.Count, 128) && !running; ++i) running = active.Data[i] == m_loadoutOp;
            }
            op = running ? "its Kismet op is STILL RUNNING" : "its Kismet op finished";
        }
        Log(std::string("MissionIntro: ") + (m_loadoutTries > 4 ? "the player closed the weapon loadout screen"
                                             : m_loadoutTries > 0 ? "covered and closed the weapon loadout screen (the host picks; squadmate weapons come from Squad -> Loadout)"
                                                                  : "the weapon loadout screen closed (not by us)") +
            "; " + (paused ? "the game is STILL PAUSED" : "the game runs") + ", " + (hidden ? "our pawn is STILL HIDDEN" : "our pawn is visible") + ", " + op);
        m_loadoutGui = m_loadoutOp = nullptr;
        if (m_client == ClientState::Idle) m_line.clear();
        return;
    }
    if (m_loadoutGui) {
        if (!eb.IsLiveObject(m_loadoutGui) || eb.IsPendingKill(m_loadoutGui) || !eb.IsA(m_loadoutGui, "SFXGUI_WeaponSelection")) {
            Log("MissionIntro: the weapon loadout screen went away");
            m_loadoutGui = m_loadoutOp = nullptr;
            if (m_client == ClientState::Idle) m_line.clear();
            return;
        }
        Parms::BoolReturn open{ 0 };
        eb.Call(m_loadoutGui, "IsOpen", "SFXGUIMovie", &open);
        if (!open.ReturnValue) { m_loadoutClosedMs = now; return; }
        if (m_loadoutTries > 4) return;          // gave up: the player closes it
        m_cover = true;
        m_line = "Skipping the weapon loadout: the host picks Shepard's weapons; your squadmate's are in the overlay (Squad -> Loadout).";
        const bool loaded = (Field<uint32_t>(m_loadoutGui, WeaponSelection_Flags40C) & WeaponSelection_bLoadoutLoaded) != 0;
        if (!loaded || now < m_loadoutNextTryMs) return;
        // v0.18.84 (6 Nov session, problem 9: the host confirmed its squad at 22:57:05, our screen opened at 22:57:09 and its
        // Exit launched us into Kro002 at 22:57:10, 11 s before the host, which was still choosing weapons): our Exit is the
        // launch, so it waits, covered, until the host has left the map we launch from (120 s at most: the launch gives up at 150)
        if (m_loadoutTries == 0) {
            const std::string& hostMap = WorldSync::Get().HostMap();
            // v0.21.20 (ME3 demo 30 Nov, item 1: we launched 7 s before the host): a player who joined on the Normandy has no
            // host map (the host announces missions and travel only), so "the host is here" never held. Now we wait until
            // the host has announced a mission map other than ours.
            const bool hostHere = hostMap.empty() || !EngineBridge::IsCombatMissionMap(hostMap) ||
                                  _stricmp(hostMap.c_str(), eb.MapName().c_str()) == 0;
            if (hostHere && now - m_loadoutOpenMs < 120000.0) {
                m_line = "Waiting for the host to choose Shepard's weapons...";
                if (!m_loadoutHostWaitLogged) {
                    m_loadoutHostWaitLogged = true;
                    Log("MissionIntro: the weapon loadout screen waits, covered: the host is still on " + (hostMap.empty() ? std::string("our ship (no mission announced yet)") : hostMap) + " (its own weapon selection)");
                }
                return;
            }
            // v0.21.46 (automation item 5): the v0.21.20 fix holds: our loadout closes because the host announced its mission
            // map, not because the 120 s wait ran out
            COOP_EXPECT_MSG(!hostHere, "V2120-1", "our weapon loadout closed after the 120 s wait; the host's map is still " +
                            (hostMap.empty() ? std::string("unannounced") : hostMap));
            if (m_loadoutHostWaitLogged)
                Log(std::string("MissionIntro: ") + (hostHere ? "the host is still on " + hostMap + " after 120 s; closing ours anyway"
                                                             : "the host left for " + hostMap + "; closing our weapon loadout screen") +
                    " (" + std::to_string(static_cast<int>((now - m_loadoutOpenMs) / 1000.0)) + " s after it opened)");
        }
        if (m_loadoutTries == 4) {
            ++m_loadoutTries;
            m_cover = false;
            m_line.clear();
            Log("MissionIntro: the weapon loadout screen didn't close after 4 Exit calls; left to the player (Done/Back)");
            return;
        }
        ++m_loadoutTries;
        m_loadoutNextTryMs = now + 2000.0;
        const bool called = eb.Call(m_loadoutGui, "Exit", "SFXGUI_WeaponSelection", nullptr);
        Log("MissionIntro: the weapon loadout screen has its data; Exit " + std::string(called ? "called" : "FAILED") + " (try " +
            std::to_string(m_loadoutTries) + ")");
        return;
    }
    if (now > m_loadoutWatchUntilMs || now < m_nextLoadoutScanMs) return;
    UClass* guiClass = eb.FindClass("SFXGUI_WeaponSelection");
    UClass* opClass = eb.FindClass("SFXSeqAct_LaunchWeaponSelection");
    TArray<UObject*>* objs = eb.GObjects();
    if (!guiClass || !objs || !objs->Data) return;
    // v0.21.196 (me3-qa 004257: 22 to 30 ms in one frame every second, for four minutes after a launch): 20,000 objects a frame, the next
    // pass 0.75 s after the last one ended; the scripts run after the slice (ClassScan's rule)
    std::vector<UObject*> screens;
    ClassScan guis(guiClass);
    const int32_t end = std::min(objs->Count, m_loadoutCursor + 20000);
    for (int32_t i = m_loadoutCursor; i < end; ++i) {
        UObject* o = objs->Data[i];
        if (o && guis.Is(o) && !eb.IsPendingKill(o) && strncmp(eb.Name(o), "Default__", 9) != 0) screens.push_back(o);
    }
    m_loadoutCursor = end;
    if (end >= objs->Count) { m_loadoutCursor = 0; m_nextLoadoutScanMs = now + 750.0; }
    for (UObject* o : screens) {
        if (m_loadoutGui || !eb.IsLiveObject(o) || eb.IsPendingKill(o) || !eb.IsA(o, guiClass)) continue;
        Parms::BoolReturn open{ 0 };
        if (eb.Call(o, "IsOpen", "SFXGUIMovie", &open) && open.ReturnValue) m_loadoutGui = o;
    }
    if (!m_loadoutGui) return;
    ClassScan ops(opClass);
    for (int32_t i = 0; opClass && i < objs->Count && !m_loadoutOp; ++i) {
        UObject* o = objs->Data[i];
        if (o && ops.Is(o) && !eb.IsPendingKill(o) && Field<UObject*>(o, LaunchWeaponSelection_oMovie) == m_loadoutGui) m_loadoutOp = o;
    }
    m_loadoutEpoch = eb.WorldEpoch();
    m_loadoutTries = 0;
    m_loadoutOpenMs = now;
    m_loadoutHostWaitLogged = false;
    m_loadoutNextTryMs = now + 300.0;
    m_cover = true;
    Log("MissionIntro: the weapon loadout screen opened in our game during the intro (" + eb.NameWithNumber(m_loadoutGui) + ", " +
        (m_loadoutOp ? "opened by " + eb.FullPath(m_loadoutOp, 12) : std::string("no Kismet op found")) + "); covering it");
}

} // namespace ME3Coop
