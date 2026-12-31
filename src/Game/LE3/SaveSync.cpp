#include "SaveSync.hpp"
#include "CutsceneWatch.hpp"
#include "WorldSync.hpp"

#include <Windows.h>
#include <shlobj.h>
#include <algorithm>
#include <cstring>
#include <fstream>
#include <vector>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Util/Validation.hpp"
#include "EngineBridge.hpp"
#include "CoopHud.hpp"
#include "WalkBodies.hpp"
#include "MissionIntro.hpp"
#include "GameState.hpp"

namespace ME3Coop {

namespace {
std::wstring Widen(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}
std::string Narrow(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}
uint32_t AgeSeconds(const FILETIME& ft) {
    FILETIME nowFt;
    GetSystemTimeAsFileTime(&nowFt);
    ULARGE_INTEGER a, b;
    a.LowPart = ft.dwLowDateTime; a.HighPart = ft.dwHighDateTime;
    b.LowPart = nowFt.dwLowDateTime; b.HighPart = nowFt.dwHighDateTime;
    if (b.QuadPart <= a.QuadPart) return 0;
    return static_cast<uint32_t>((b.QuadPart - a.QuadPart) / 10000000ull);
}
bool StatFile(const std::wstring& path, uint32_t& size, FILETIME& mtime) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) return false;
    if (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return false;
    if (fad.nFileSizeHigh != 0) return false;
    size = fad.nFileSizeLow;
    mtime = fad.ftLastWriteTime;
    return true;
}
// SFXSaveGame.Filename may be a bare name or a path; we need "<career>\<file>.pcsav".
bool SplitEngineSaveName(const std::string& engineName, std::wstring& career, std::wstring& file) {
    std::wstring w = Widen(engineName);
    for (auto& c : w) if (c == L'/') c = L'\\';
    size_t slash = w.find_last_of(L'\\');
    if (slash == std::wstring::npos) return false;
    file = w.substr(slash + 1);
    std::wstring parent = w.substr(0, slash);
    size_t s2 = parent.find_last_of(L'\\');
    career = s2 == std::wstring::npos ? parent : parent.substr(s2 + 1);
    if (career.empty() || file.empty()) return false;
    if (file.find(L'.') == std::wstring::npos) file += L".pcsav";
    return true;
}
bool SameNoCase(const std::string& a, const std::string& b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
        return tolower(static_cast<unsigned char>(x)) == tolower(static_cast<unsigned char>(y));
    });
}
bool ReadWholeFile(const std::wstring& path, uint32_t size, std::vector<uint8_t>& out) {
    out.resize(size);
    std::ifstream f(path.c_str(), std::ios::binary);
    return f.read(reinterpret_cast<char*>(out.data()), size) && f.gcount() == static_cast<std::streamsize>(size);
}
} // namespace

SaveSync& SaveSync::Get() {
    static SaveSync instance;
    return instance;
}

std::wstring SaveSync::SaveRoot() {
    return SaveGameDirectoryW();
}

void SaveSync::Initialize() {
    NetManager::Get().RegisterHandler(PacketType::SaveStateRequest, [this](uint8_t slot, const uint8_t*, size_t) {
        if (NetManager::Get().IsHost()) HandleSaveRequest(slot);
    });
    NetManager::Get().RegisterHandler(PacketType::SaveStateResponse, [this](uint8_t, const uint8_t* d, size_t n) {
        if (NetManager::Get().IsClient()) HandleSaveResponse(d, n);
    });
    NetManager::Get().RegisterHandler(PacketType::HostMenuState, [this](uint8_t, const uint8_t* d, size_t) {   // v0.18.6 (T2)
        if (!NetManager::Get().IsClient()) return;
        HostMenuStatePacket p; memcpy(&p, d, sizeof(p));
        const uint8_t where = p.where <= HostMenuWhere::CantSaveHere ? p.where : HostMenuWhere::InGame;
        if (where == m_hostWhere) return;
        m_hostWhere = where;
        const bool cantSave = where == HostMenuWhere::CantSaveHere;   // v0.18.17 (M5.1)
        Log(std::string("SaveSync: the host is ") + (where == HostMenuWhere::MainMenu ? "at the main menu" : where == HostMenuWhere::CharacterCreation ?
            "creating a character" : cantSave ? "in a game where it can't save yet, and its last save is from elsewhere" : "in a game again") +
            (where != HostMenuWhere::InGame && m_awaitingSave ? (cantSave ? "; we wait for its save" : "; we load when it loads a save") : ""));
        // v0.18.21 (S3): following the host to a map where it can't save yet, we wait at the main menu, not in the old map
        if (cantSave && m_awaitingSave && AwaitingTravelSave())
            LeaveForMenu("The host's game can't save here yet; you join as soon as it can.", false);
        if (where != HostMenuWhere::InGame && m_awaitingSave)
            GameState::Get().SetStatus(where == HostMenuWhere::MainMenu ? "The host is at the main menu; you load when it loads a save."
                                     : cantSave ? "The host's game can't save here yet; you join as soon as it can."
                                                : "The host is creating a character; you load when it starts the game.");
    });
    NetManager::Get().RegisterHandler(PacketType::HostSaveChanged, [this](uint8_t, const uint8_t* d, size_t) {
        if (!NetManager::Get().IsClient()) return;
        HostSaveChangedPacket p; memcpy(&p, d, sizeof(p));
        HandleSaveChanged(p);
    });
}

void SaveSync::Tick() {
    NetManager& net = NetManager::Get();
    if (!net.IsHost()) { m_baselined = false; m_announceTries = 0; m_saveWanted = false; m_seenEpoch = 0; m_reloadPending = false; m_lastWorldMap.clear(); m_sentWhere = 0xFF; }
    if (!net.IsClient()) { m_client = HostSaveStatus{}; m_advertCrc = m_advertSize = 0; m_awaitingSave = false; m_loadAfterDownload = false; m_menuLoad.pending = false; m_loadCheck.active = false; m_leave = LeaveMenu{}; m_hostWhere = HostMenuWhere::InGame; }
    const double now = EngineBridge::NowMs();
    if (!net.IsClient()) SpotWorldTick(now);                     // v0.18.17 (M5.1): also before hosting
    if (net.IsHost() && net.IsActive()) HostMenuStateTick(now);   // v0.18.6 (T2)
    if (net.IsClient() && net.IsHandshaken()) {
        ClientNoSaveTick();                               // every frame: Kismet can clear the flag
        ClientWorldWatch(now);
        LeaveTick(now);                                   // v0.17.0: before MenuLoadTick (it needs the menu)
        // v0.18.6 (T2): the join fallback counts only while the host is in a game; at its main menu we wait for its load.
        if (m_awaitingSave && m_hostWhere != HostMenuWhere::InGame) m_awaitSinceMs = now;
        // v0.18.21 (WORKLIST_2026-10-27 S3: the host went from the Citadel to BioP_Nor, where its level can't save, and both
        // clients fell back to the 22-minute-old Citadel ChapterSave): after a travel the host's last save is from another
        // map, so a client that follows the host never falls back; it waits for the host's save in the new map.
        if (m_awaitingSave && !m_awaitFellBack && m_awaitSinceMs > 0 && now - m_awaitSinceMs > kAwaitFallbackMs && AwaitingTravelSave()) {
            m_awaitFellBack = true;
            Log("SaveSync: no new host save after " + std::to_string(static_cast<int>(kAwaitFallbackMs / 1000)) + " s (" + m_awaitWhy +
                "); its last save is from another map, so we keep waiting for its save there");
            GameState::Get().SetStatus("The host's game can't save here yet; you join as soon as it can.");
        }
        if (m_awaitingSave && !m_awaitFellBack && m_awaitSinceMs > 0 && now - m_awaitSinceMs > kAwaitFallbackMs) {   // v0.17.0 (P5.2)
            m_awaitFellBack = true;
            Log("SaveSync: no new host save after " + std::to_string(static_cast<int>(kAwaitFallbackMs / 1000)) + " s (" + m_awaitWhy +
                "); fetching the host's last save instead");
            GameState::Get().SetStatus("The host can't save right now; loading its last save instead.");
            // v0.18.4 (WORKLIST_2026-10-20d S2.7, Atlas loaded twice at 21:22-21:23): the fallback is the join's save; the
            // host's save that comes later is offered (status line), not loaded on its own.
            m_awaitingSave = false;
            m_fellBackMs = now;
            RequestHostSave(true);
        }
        MenuLoadTick(now);                                // v0.11.0
        LoadCheckTick(now);                               // v0.18.20 (Q2)
    } else {
        RestoreNoSave();
        m_watchBaselined = false;
        m_watchEpoch = 0;
        m_expectUntilMs = 0;
    }
    if (!net.IsActive()) return;
    if (now - m_lastPollMs < 1000.0) return;
    m_lastPollMs = now;
    if (net.IsHost()) { HostTick(); HostSaveRequestTick(now); } else { ClientTick(); if (net.IsClient() && net.IsHandshaken()) WrongMapTick(now); }
}

// ===========================================================================
// Host: announce save changes
// ===========================================================================
void SaveSync::HostTick() {
    EngineBridge& eb = EngineBridge::Get();
    const void* obj = eb.CurrentSaveGame();
    const std::string name = obj ? eb.CurrentSaveFilename() : std::string();
    if (!m_baselined) {
        m_baselined = true;
        m_lastSaveObj = obj;
        m_lastSaveName = name;
        m_diskSave = HostSaveInfo{};
        HostSaveInfo newest = NewestSaveOnDisk();
        m_lastWriteTime = newest.valid ? newest.writeTime : 0;
        m_settlingWriteTime = 0;
        Log("SaveSync: hosting from engine save '" + name + "'; newest on disk " +
            (newest.valid ? newest.career + "/" + newest.file : std::string("(none)")));
        return;
    }
    LoadStartTick();                       // v0.21.188
    // v0.4.8. Stage 3 run 8: when the host died, the game reloaded the mission (a new world on the
    // same map) from its last save, but the engine's current save name didn't change, so nothing
    // was announced and the client kept playing the old world (enemies invisible to it). A new
    // world on the same mission map means the host reloaded: announce the newest save as loaded.
    {
        const std::string mapNow = eb.MapName();
        const uint64_t epoch = eb.WorldEpoch();
        if (epoch != m_seenEpoch) {
            if (m_seenEpoch != 0) { m_reloadPending = true; m_announcedSinceReload = false; }
            m_seenEpoch = epoch;
        }
        const bool mapKnown = !mapNow.empty() && mapNow != "None";
        if (m_reloadPending && mapKnown && eb.WorldSettled()) {
            m_reloadPending = false;
            if (SameNoCase(mapNow, m_lastWorldMap) && EngineBridge::IsCombatMissionMap(mapNow) && !m_announcedSinceReload) {
                if (EarlyLoadAnnounced(EngineSaveInfo())) {
                    m_announcedSinceReload = true;
                } else if (const HostSaveInfo back = ResumedSaveInfo(); back.valid) {   // v0.21.63: was the newest on disk
                    Log("SaveSync: host reloaded " + mapNow + " (death or checkpoint load); clients reload " + back.career + "/" + back.file);
                    if (AnnounceSave(back, SaveChangeKind::Loaded) && back.writeTime > m_lastWriteTime) m_lastWriteTime = back.writeTime;
                } else {
                    Log("SaveSync: host reloaded " + mapNow + ", but which save isn't known; clients are not sent along");
                    if (NetManager::Get().ConnectedClientCount() > 0)
                        GameState::Get().SetStatus("The mod can't tell which save your game went back to, so the other players stay behind. "
                                                   "Load a save from Load Game: they follow that.");
                }
            } else if (SameNoCase(mapNow, m_lastWorldMap) && !m_announcedSinceReload) {
                // v0.17.0 (P5.1, two-PC 23:16/23:17: the host loaded the save it had just made and nothing was announced:
                // the 20 s since the last announcement hid it). Any new world on the same map is a load.
                // v0.11.1 (two-PC watcher run R2, J10): outside missions a new world on the same map is a
                // load. When the host loads the save it last announced (the one made for a joining
                // client), the engine-save check below sees "already announced" and stays silent, and
                // the client keeps the old world. Announce the engine's save as loaded.
                HostSaveInfo engine = EngineSaveInfo();
                const bool early = EarlyLoadAnnounced(engine);
                if (!early)   // v0.21.63: CurrentSaveGame's file name doesn't follow the saves written since; a resume restores those
                    if (const HostSaveInfo back = ResumedSaveInfo(); back.valid) engine = back;
                if (early) {
                    m_announcedSinceReload = true;
                    m_lastSaveObj = obj;
                    m_lastSaveName = name;
                } else if (engine.valid) {
                    Log("SaveSync: host loaded " + engine.career + "/" + engine.file + " on " + mapNow + " (new world); clients reload it");
                    if (AnnounceSave(engine, SaveChangeKind::Loaded)) {
                        m_lastSaveObj = obj;
                        m_lastSaveName = name;
                        if (engine.writeTime > m_lastWriteTime) m_lastWriteTime = engine.writeTime;
                    }
                }
            }
        }
        if (mapKnown && !m_reloadPending) m_lastWorldMap = mapNow;
    }

    // v0.4.3: clients follow us into a mission by waiting for our map announcement, then for our
    // first save there. Hold save announcements in a mission map until that announcement has gone
    // out (at most 60 s), so a save written during the load is not taken for a Normandy save.
    const std::string map = eb.MapName();
    if (EngineBridge::IsCombatMissionMap(map) && !WorldSync::Get().HostAnnouncedMap(map)) {
        const double now = EngineBridge::NowMs();
        if (m_holdMap != map) { m_holdMap = map; m_holdSinceMs = now; }
        if (now - m_holdSinceMs < 60000.0) return;
    }

    // 1. The engine switched saves (the host loaded one). Its file is the session's save now.
    const bool changed = obj != m_lastSaveObj || name != m_lastSaveName;
    if (changed && !name.empty()) {
        // The engine may name a new save before the file is on disk: retry for a few seconds,
        // then fall back to the newest file rather than staying silent.
        m_diskSave = HostSaveInfo{};
        const HostSaveInfo engine = EngineSaveInfo();
        if (engine.valid && engine.fullPath == m_lastAnnouncedPath && engine.writeTime == m_lastAnnouncedWrite) {
            // The engine caught up with a save the disk watch already announced.
            m_lastSaveObj = obj;
            m_lastSaveName = name;
            m_announceTries = 0;
            return;
        }
        if (AnnounceHostSave(++m_announceTries >= 10)) {
            m_lastSaveObj = obj;
            m_lastSaveName = name;
            m_announceTries = 0;
            HostSaveInfo newest = NewestSaveOnDisk();
            if (newest.valid && newest.writeTime > m_lastWriteTime) m_lastWriteTime = newest.writeTime;
        }
        return;
    }
    if (changed) { m_lastSaveObj = obj; m_lastSaveName = name; }

    // 2. A save file was written: a new slot, an overwrite, an autosave or a checkpoint.
    // v0.4.3 single-PC test: SFXEngine.CurrentSaveGame does not follow in-game saves, so watch
    // the disk. Stage 3 run 1: clients follow the host into a mission through its first save there.
    HostSaveInfo newest = NewestSaveOnDisk();
    if (!newest.valid || newest.writeTime == 0) return;
    if (m_lastWriteTime == 0 || newest.writeTime < m_lastWriteTime) { m_lastWriteTime = newest.writeTime; return; }
    if (newest.writeTime == m_lastWriteTime) return;
    // Announce only once the write time has held for a whole poll (1 s): the CRC must not be
    // taken from a half-written file.
    if (newest.writeTime != m_settlingWriteTime) { m_settlingWriteTime = newest.writeTime; return; }
    newest.fromEngine = true;            // the host's own latest save, not a guess
    m_diskSave = newest;
    if (AnnounceSave(newest, SaveChangeKind::Saved)) {
        m_lastWriteTime = newest.writeTime;
    } else {
        m_diskSave = HostSaveInfo{};
    }
}

// v0.18.21 (WORKLIST_2026-10-27 S4: 21:40 the host's map changed at 03.47 and "host loaded .../Save_0013.pcsav; announced
// to clients" came at 11.58, after its world settled; the clients started 8 s late): the Load menu's callback names the
// save before the old world goes, so the clients are told at once. The settled-world paths below don't announce it again.
void SaveSync::OnLoadStarting(const std::string& career, uint8_t type, int32_t index) {
    NetManager& net = NetManager::Get();
    if (!net.IsHost() || !net.IsActive() || !EngineBridge::Get().IsOnGameThread()) return;
    m_loadStartMs = EngineBridge::NowMs();   // v0.21.188
    m_loadStartEpoch = EngineBridge::Get().WorldEpoch();
    m_loadStartTold = false;
    HostSaveInfo info;
    std::string why;
    if (!SaveFromDescriptor(career, type, index, info, why)) {
        Log("SaveSync: a load starts, not announced early (" + why + "); announced when the world settles");
        return;
    }
    Log("SaveSync: a load of " + career + "/" + info.file + " starts (the Load menu); clients are told now");
    if (!AnnounceSave(info, SaveChangeKind::Loaded)) return;
    m_earlyLoadPath = info.fullPath;
    m_earlyLoadMs = EngineBridge::NowMs();
    if (info.writeTime > m_lastWriteTime) m_lastWriteTime = info.writeTime;
    m_loadStartTold = type != Sdk::SaveGameType_Chapter;   // a chapter save can open a mission's squad screen: its later save still counts
}

// v0.21.188 (E4229-1, me3-qa 004229: the host loaded the clone mission's AutoSave 6 s after it had come to the hotel; the hotel's
// ChapterSave, written 1 s before the load, went out from the mission as "the save for the mission", and the client loaded it and stood in
// the hotel for 4 min): what the old world wrote is taken as seen, until the first look at the new one.
void SaveSync::LoadStartTick() {
    if (m_loadStartMs <= 0) return;
    EngineBridge& eb = EngineBridge::Get();
    const bool oldWorld = eb.WorldEpoch() == m_loadStartEpoch;
    if (oldWorld && EngineBridge::NowMs() - m_loadStartMs > 60000.0) { m_loadStartMs = 0; return; }   // the load never came
    if (!oldWorld && (eb.MapName().empty() || eb.MapName() == "None")) return;
    const HostSaveInfo newest = NewestSaveOnDisk();
    bool before = newest.valid;
    if (before && !oldWorld) {
        FILETIME ft{};
        GetSystemTimeAsFileTime(&ft);
        const uint64_t nowFt = (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
        before = newest.writeTime + static_cast<uint64_t>(eb.MsSinceWorldStart() * 10000.0) < nowFt;
    }
    if (before && newest.writeTime > m_lastWriteTime) {
        Log("SaveSync: " + newest.career + "/" + newest.file + " was written before the load, in the world we left; it is not sent to the clients");
        if (m_saveWantedWrite == m_lastWriteTime) m_saveWantedWrite = newest.writeTime;   // a save asked for still has to be made
        m_lastWriteTime = newest.writeTime;
        m_settlingWriteTime = 0;
    }
    if (!oldWorld) {
        m_toldLoadEpoch = m_loadStartTold ? eb.WorldEpoch() : 0;
        m_loadStartMs = 0;
    }
}

bool SaveSync::TakeHostLoadUnderWay() {
    if (!m_hostLoadMapDue) return false;
    m_hostLoadMapDue = false;
    return EngineBridge::NowMs() - m_hostLoadMs < 90000.0 && (m_loadAfterDownload || m_menuLoad.pending || m_loadCheck.active);
}

// v0.21.188 (E4229-1): nothing said that our map wasn't the host's, and nothing brought us back until the host loaded again.
void SaveSync::WrongMapTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    const std::string& theirs = WorldSync::Get().HostMap();
    const std::string& mine = eb.MapName();
    if (theirs.empty() || SameNoCase(theirs, mine)) { m_wrongMapSinceMs = 0; if (!theirs.empty()) m_wrongMapAsked.clear(); return; }
    const auto& set = GameState::Get().Settings();
    const bool busy = !eb.InGame() || !eb.WorldSettled() || SameNoCase(mine, "EntryMenu") || SameNoCase(theirs, "EntryMenu") || SameNoCase(theirs, "BioP_Char") ||
                      m_hostWhere != HostMenuWhere::InGame || m_awaitingSave || !WorldSync::Get().AwaitingMissionSave().empty() || m_loadAfterDownload ||
                      m_menuLoad.pending || m_loadCheck.active || m_leave.pending || MissionIntro::Get().ClientIntroBusy() ||
                      !set.autoFollowMap.load() || !set.autoLoadHostSave.load();
    if (busy || SameNoCase(m_wrongMapAsked, theirs)) { m_wrongMapSinceMs = 0; return; }
    if (m_wrongMapSinceMs <= 0) { m_wrongMapSinceMs = now; return; }
    if (now - m_wrongMapSinceMs < 20000.0) return;
    m_wrongMapSinceMs = 0;
    m_wrongMapAsked = theirs;
    Log("SaveSync: we are on " + mine + ", the host on " + theirs + ", for 20 s with nothing under way; asking for the host's save (once)");
    RequestHostSave(true);
}

// The file a save descriptor names (SFXEngine.SFXSaveDescriptor: career folder, type, number).
bool SaveSync::SaveFromDescriptor(const std::string& career, uint8_t type, int32_t index, HostSaveInfo& info, std::string& why) {
    std::string file;
    if (type == Sdk::SaveGameType_Manual) {
        char b[32];
        snprintf(b, sizeof(b), "Save_%04d.pcsav", index);
        file = b;
    } else {
        file = type == Sdk::SaveGameType_Quick ? "QuickSave.pcsav" : type == Sdk::SaveGameType_Auto ? "AutoSave.pcsav" : type == Sdk::SaveGameType_Chapter ? "ChapterSave.pcsav" : "";
    }
    const std::wstring root = SaveRoot();
    if (file.empty() || root.empty() || !IsSafePathComponent(career)) {
        why = "career '" + career + "', type " + std::to_string(type) + ", index " + std::to_string(index) + ": name unknown";
        return false;
    }
    info = HostSaveInfo{};
    info.fullPath = root + L"\\" + Widen(career) + L"\\" + Widen(file);
    uint32_t size = 0; FILETIME mt{};
    if (!StatFile(info.fullPath, size, mt)) {
        why = career + "/" + file + " isn't there";
        return false;
    }
    info.valid = true;
    info.fromEngine = true;
    info.career = career;
    info.file = file;
    info.sizeBytes = size;
    info.ageSeconds = AgeSeconds(mt);
    info.writeTime = (static_cast<uint64_t>(mt.dwHighDateTime) << 32) | mt.dwLowDateTime;
    return true;
}

// v0.21.64 (me3-qa, the probe "manualsave <n>"): a new save made by hand in the current career, as the Save menu makes one
// (SFXSFHandler_Save: bCanWriteSaveToStorage, then BioPlayerController.SaveGame(index); SFXGame.txt #15744). Never over a file.
// v0.21.147 (003786, the probe "forcesave <n>"): force = without asking CanSave, to see whether a save made during BioP_End002's
// opening (game mode 10) loads on a client. A probe only: the mod itself never saves past CanSave.
void SaveSync::ProbeManualSave(int32_t index, bool force) {
    EngineBridge& eb = EngineBridge::Get();
    auto refuse = [](const std::string& why) { Log("SaveSync: manualsave refused: " + why); };
    if (index < 1 || index > 9999) return refuse("give a save number, 1 to 9999");
    char file[32];
    snprintf(file, sizeof(file), "Save_%04d.pcsav", static_cast<int>(index));
    UObject* engine = eb.SfxEngine();
    Sdk::Parms::GetCurrentSaveDescriptor d{};
    if (!engine || !eb.Call(engine, "GetCurrentSaveDescriptor", "SFXEngine", &d)) return refuse("the current career can't be read");
    const std::string career = EngineBridge::FStringToUtf8(d.ReturnValue.Career);
    const std::wstring root = SaveRoot();
    if (career.empty() || root.empty() || !IsSafePathComponent(career)) return refuse("the current career is unknown ('" + career + "')");
    const std::wstring path = root + L"\\" + Widen(career) + L"\\" + Widen(file);
    const DWORD attr = GetFileAttributesW(path.c_str());
    const DWORD err = attr == INVALID_FILE_ATTRIBUTES ? GetLastError() : ERROR_SUCCESS;
    if (attr != INVALID_FILE_ATTRIBUTES) return refuse(career + "/" + file + " exists already");
    if (err != ERROR_FILE_NOT_FOUND) return refuse(career + "/" + file + " can't be checked (error " + std::to_string(err) + ")");
    std::string why;
    const bool can = eb.CanSave(&why);
    if (!can && !force) return refuse("the game's CanSave says no" + (why.empty() ? std::string() : " (" + why + ")"));
    Field<uint32_t>(engine, Sdk::SFXEngine_FlagsDEC) |= Sdk::SFXEngine_bCanWriteSaveToStorage;
    Sdk::Parms::SaveGameByIndex p{};
    p.SaveIndex = index;
    const bool ok = eb.Call(eb.PC(), "SaveGame", "BioPlayerController", &p);
    Log("SaveSync: manualsave " + career + "/" + file + ": " + (ok ? (can ? "called (CanSave yes)" : "called, FORCED (CanSave no: " + why + ")") : "FAILED, BioPlayerController.SaveGame can't be called"));
}

// v0.21.63 (R2431-1, 002431: the host loaded an older save, died and pressed Resume; it came back in that save, the clients were
// sent to the newer Quick Save): the game resumes the save it last loaded or wrote, not the newest on disk. SFXEngine keeps it:
// LoadSaveFromCallback and SaveGameCallback both call SetCurrentSaveGame(Descriptor), and SFXEngine.ResumeGame asks
// GetCurrentSaveDescriptor (SFXGame.txt #2746, #2762).
HostSaveInfo SaveSync::ResumedSaveInfo() {
    EngineBridge& eb = EngineBridge::Get();
    HostSaveInfo info;
    std::string why = "SFXEngine.GetCurrentSaveDescriptor can't be called";
    Sdk::Parms::GetCurrentSaveDescriptor d{};
    UObject* engine = eb.SfxEngine();
    if (engine && eb.Call(engine, "GetCurrentSaveDescriptor", "SFXEngine", &d) &&
        SaveFromDescriptor(EngineBridge::FStringToUtf8(d.ReturnValue.Career), d.ReturnValue.Type, d.ReturnValue.Index, info, why)) {
        if (m_lastAnnounced.valid)
            COOP_EXPECT_MSG(_wcsicmp(m_lastAnnounced.fullPath.c_str(), info.fullPath.c_str()) == 0, "V2163-1",
                            "the game's current save is " + info.career + "/" + info.file + ", the last one loaded or written here was " +
                            m_lastAnnounced.career + "/" + m_lastAnnounced.file);
        return info;
    }
    Log("SaveSync: the game's current save isn't known (" + why + ")");
    return HostSaveInfo{};
}

bool SaveSync::EarlyLoadAnnounced(const HostSaveInfo& engine) {
    if (m_earlyLoadMs <= 0 || EngineBridge::NowMs() - m_earlyLoadMs > 120000.0) return false;
    const bool same = engine.valid && _wcsicmp(engine.fullPath.c_str(), m_earlyLoadPath.c_str()) == 0;
    m_earlyLoadMs = 0;
    if (same) Log("SaveSync: the new world is " + engine.career + "/" + engine.file + ", announced when its load started");
    return same;
}

bool SaveSync::AnnounceHostSave(bool allowFallback) {
    HostSaveInfo info = GetHostSaveInfo();
    if (!info.valid || (!info.fromEngine && !allowFallback)) return false;
    const bool ok = AnnounceSave(info, info.ageSeconds <= 15 ? SaveChangeKind::Saved : SaveChangeKind::Loaded);
    return ok || allowFallback;
}

bool SaveSync::AnnounceSave(const HostSaveInfo& info, uint8_t kind) {
    if (info.sizeBytes == 0 || info.sizeBytes > kMaxSaveFileBytes) return true;   // HandleSaveRequest refuses it too
    std::vector<uint8_t> bytes;
    if (!ReadWholeFile(info.fullPath, info.sizeBytes, bytes)) return false;

    HostSaveChangedPacket p{};
    p.kind = kind;
    CopyToField(p.careerFolder, info.career);
    CopyToField(p.saveFileName, info.file);
    p.sizeBytes = info.sizeBytes;
    p.crc32 = Crc32(bytes.data(), bytes.size());
    p.ageSeconds = info.ageSeconds;
    if (NetManager::Get().ConnectedClientCount() > 0) NetManager::Get().Broadcast(CH_LOBBY, p, true);
    m_lastAnnouncedPath = info.fullPath;
    m_lastAnnouncedWrite = info.writeTime;
    m_lastAnnounced = info;
    m_lastAnnounceMs = EngineBridge::NowMs();
    {
        FILETIME now{};
        GetSystemTimeAsFileTime(&now);
        m_lastAnnounceFt = (static_cast<uint64_t>(now.dwHighDateTime) << 32) | now.dwLowDateTime;
    }
    if (m_reloadPending) m_announcedSinceReload = true;
    RecordSpot(info, p.kind == SaveChangeKind::Saved ? "saved" : "loaded");   // v0.18.17 (M5.1)
    Log(std::string("SaveSync: host ") + (p.kind == SaveChangeKind::Saved ? "saved " : "loaded ") + info.career + "/" +
        info.file + (info.fromEngine ? "" : " (newest on disk - engine save unknown)") + "; announced to clients");
    return true;
}

// ===========================================================================
// Client: react to the host's save
// ===========================================================================
std::string SaveSync::LocalCareer(const std::string& hostCareer) {
    if (!GameState::Get().Settings().coopSavesApart.load() || hostCareer.rfind("Coop_", 0) == 0) return hostCareer;
    const std::string mapped = "Coop_" + hostCareer;
    return IsSafePathComponent(mapped) ? mapped : hostCareer;
}

bool SaveSync::LocalCopyMatches(const std::string& career, const std::string& file, uint32_t size, uint32_t crc) {
    const std::wstring root = SaveRoot();
    if (root.empty() || crc == 0) return false;
    const std::wstring path = root + L"\\" + Widen(LocalCareer(career)) + L"\\" + Widen(file);
    uint32_t localSize = 0; FILETIME mt{};
    if (!StatFile(path, localSize, mt) || localSize != size) return false;
    std::vector<uint8_t> bytes;
    return ReadWholeFile(path, localSize, bytes) && Crc32(bytes.data(), bytes.size()) == crc;
}

void SaveSync::HandleSaveChanged(const HostSaveChangedPacket& p) {
    const std::string career = SafeString(p.careerFolder);
    const std::string file = SafeString(p.saveFileName);
    if (!IsSafePathComponent(career) || !IsSafeSaveFileName(file)) {
        Log("SaveSync: ignored host save announcement with unsafe name '" + career + "/" + file + "'");
        return;
    }
    if (p.kind == SaveChangeKind::Saved) CoopHud::Get().EndSaveWait();   // v0.21.178
    m_client.known = true;
    m_client.career = career;
    m_client.file = file;
    m_client.ageSeconds = p.ageSeconds;
    m_advertSize = p.sizeBytes;
    m_advertCrc = p.crc32;
    m_client.haveCopy = LocalCopyMatches(career, file, p.sizeBytes, p.crc32);
    ClientTick();   // refresh loadedHere now

    const bool loaded = p.kind == SaveChangeKind::Loaded;
    const std::string what = career + "/" + file;
    Log(std::string("SaveSync: host ") + (loaded ? "loaded " : "saved ") + what +
        (m_client.haveCopy ? " (identical copy already here)" : ""));
    if (!loaded) {
        // Waiting for the host's save (we just joined, or the host started a mission)? This is it.
        // v0.4.3 followed missions this way; v0.4.4 also downloads and loads it by itself.
        const std::string waitMap = WorldSync::Get().AwaitingMissionSave();
        if (!waitMap.empty() || m_awaitingSave) {
            const std::string why = !waitMap.empty() ? "the mission " + waitMap : m_awaitWhy;
            WorldSync::Get().ClearAwaitingMissionSave();
            m_awaitingSave = false;
            Log("SaveSync: host's save for " + why + ": " + what);
            if (m_client.haveCopy && PlayingCopy(what, waitMap)) {   // v0.21.224 (E4469-1: 12 s out of Earth's intro for the same file)
                Log("SaveSync: that is the copy we " + std::string(m_loadCheck.active ? "are loading" : "play") + " already; not loading it again");
                return;
            }
            FetchAndLoad(career, file, "Host saved for " + why + ".");
            return;
        }
        if (!m_client.loadedHere) {
            const bool afterFallback = m_fellBackMs > 0 && EngineBridge::NowMs() - m_fellBackMs < 300000.0;   // v0.18.4 (S2.7)
            if (afterFallback) Log("SaveSync: the host's newer save " + what + " came after we loaded its last one; not loading it again");
            GameState::Get().SetStatus("Host saved " + what + "." + (afterFallback ? " Diagnostics > Get host save loads the newer one." : ""));
        }
        return;
    }
    // The host loaded a different save: our world mirrors its old one (stage 2: a host load
    // mid-session crashed the client), so leave it. With the file already here, load it at once.
    m_hostLoadMs = EngineBridge::NowMs();          // v0.18.6 (T1.4)
    m_hostLoadEpoch = EngineBridge::Get().WorldEpoch();
    m_hostLoadMapDue = !SameNoCase(file, "ChapterSave.pcsav");   // v0.21.188
    m_awaitingSave = false;
    WorldSync::Get().ClearAwaitingMissionSave();
    const bool autoLoad = GameState::Get().Settings().autoLoadHostSave.load();
    if (m_client.haveCopy && autoLoad) {
        LoadNow(career, file, "Host loaded " + what + ".");   // v0.11.0: from the main menu (LoadNow goes there first)
        return;
    }
    LeaveForMenu("Host loaded a different save.", false);
    if (m_client.haveCopy) {
        GameState::Get().SetStatus("Host loaded " + what + ". You have it: load it from Load Game to match.");
    } else if (GameState::Get().Settings().autoFetchHostSave.load()) {
        FetchAndLoad(career, file, "Host loaded " + what + ".");
    } else {
        GameState::Get().SetStatus("Host loaded " + what + ". Diagnostics > Get host save loads it.");
    }
}

// v0.4.4 (stage 3 run 2: joining took a manual save on the host and a manual load here).
void SaveSync::AwaitHostSave(const std::string& why) {
    m_awaitingSave = true;
    m_awaitWhy = why;
    m_awaitSinceMs = EngineBridge::NowMs();
    m_awaitFellBack = false;
    Log("SaveSync: waiting for the host's save (" + why + ")");
    GameState::Get().SetStatus("Waiting for the host to save (" + why + "). It downloads and loads by itself. "
                               "If nothing happens, the host may be in combat or a cutscene; or use Diagnostics > Get host save.");
}

void SaveSync::FetchAndLoad(const std::string& career, const std::string& file, const std::string& why) {
    if (m_client.haveCopy && SameNoCase(career, m_client.career) && SameNoCase(file, m_client.file) &&
        LocalCopyMatches(career, file, m_advertSize, m_advertCrc)) {
        LoadNow(career, file, why);
        return;
    }
    GameState::Get().SetStatus(why + " Downloading " + file + "...");
    RequestHostSave(true);
}

// v0.14.0 (stage 9 F3): the host named its chapter save for the mission intro. Our copy isn't known to
// match (no CRC), so it is fetched; the host sends the save it last announced, which is that one.
void SaveSync::LoadHostFile(const std::string& career, const std::string& file, const std::string& why) {
    if (!IsSafePathComponent(career) || !IsSafeSaveFileName(file)) {
        Log("SaveSync: ignored an unsafe save name for " + why + ": '" + career + "/" + file + "'");
        return;
    }
    m_client.known = true;
    m_client.career = career;
    m_client.file = file;
    m_client.haveCopy = false;
    m_advertSize = 0;
    m_advertCrc = 0;
    m_awaitingSave = false;
    WorldSync::Get().ClearAwaitingMissionSave();
    Log("SaveSync: fetching the host's " + career + "/" + file + " for " + why);
    FetchAndLoad(career, file, "The host is at squad selection (" + why + ").");
}

// v0.21.224 (E4469-1): is this the copy our game runs from (or is loading now)? The caller knows our file equals the announced one; m_playing says
// it hasn't been written since we loaded it. With a mission awaited we must be on its map too, else its save still has to come.
bool SaveSync::PlayingCopy(const std::string& what, const std::string& waitMap) {
    if (m_playing.empty() || !SameNoCase(m_playing, what) || m_leave.pending || m_menuLoad.pending) return false;
    if (m_loadCheck.active) return true;
    const std::string& map = EngineBridge::Get().MapName();
    return !SameNoCase(map, "EntryMenu") && (waitMap.empty() || SameNoCase(map, waitMap));
}

void SaveSync::LoadNow(const std::string& career, const std::string& file, const std::string& why, int tries) {
    if (!GameState::Get().Settings().autoLoadHostSave.load()) {
        GameState::Get().SetStatus(why + " " + file + " is here: load it from Load Game.");
        return;
    }
    m_loadCheck.active = false;   // v0.18.20 (Q2): a newer load replaces the one being checked
    // v0.11.0 (two-PC crash 19:55: a load inside the running world): always load from the main menu.
    if (!SameNoCase(EngineBridge::Get().MapName(), "EntryMenu")) {
        m_menuLoad = MenuLoad{ true, career, file, why, EngineBridge::NowMs(), 0, 0, tries };
        Log("SaveSync: going to the main menu first, then loading " + career + "/" + file + " there");
        LeaveForMenu(why, true);
        return;
    }
    m_menuLoad.pending = false;
    Log("SaveSync: loading the host's save " + career + "/" + file + " (" + why + ")");
    ExpectWorldChange("loading the host's save: " + why);
    if (EngineBridge::Get().LoadSaveFile(LocalCareer(career), file)) {
        GameState::Get().SetStatus(why + " Loading " + file + "...");
        m_loadingFile = file;
        m_playing = career + "/" + file;   // v0.21.224
        m_loadCheck = LoadCheck{ true, career, file, why, EngineBridge::Get().WorldEpoch(), EngineBridge::NowMs(), tries };
    } else {
        GameState::Get().SetStatus(why + " Could not load " + file + " automatically: use Load Game.");
    }
}

bool SaveSync::HostWorldChanging() const {
    if (m_leave.pending || m_menuLoad.pending) return true;
    return m_hostLoadMs > 0 && EngineBridge::Get().WorldEpoch() == m_hostLoadEpoch && EngineBridge::NowMs() - m_hostLoadMs < 90000.0;
}

void SaveSync::LeaveForMenu(const std::string& why, bool force) {
    if (SameNoCase(EngineBridge::Get().MapName(), "EntryMenu")) return;
    if (!m_leave.pending) Log("SaveSync: leaving for the main menu once the world is idle (" + why + ")");
    m_leave.pending = true;
    m_leave.why = why;
    m_leave.force = m_leave.force || force;
    m_leave.sinceMs = m_leave.sinceMs > 0 ? m_leave.sinceMs : EngineBridge::NowMs();
    GameState::Get().SetStatus(why + " Returning to the main menu...");
}

void SaveSync::LeaveTick(double now) {
    if (!m_leave.pending) return;
    EngineBridge& eb = EngineBridge::Get();
    if (SameNoCase(eb.MapName(), "EntryMenu")) { m_leave = LeaveMenu{}; return; }
    std::string wait;
    if (!eb.WorldSettled()) wait = "the world is still loading";
    else if (eb.MsSinceLastPossess() < 1000.0) wait = "a possession change just happened";
    else {
        std::string first;
        if (CutsceneWatch::Get().PlayingCount(&first) > 0) wait = "matinee " + first + " is playing";
        else {
            const std::string lvl = eb.StreamingPendingLevel();
            if (!lvl.empty()) wait = "level " + lvl + " is streaming";
        }
    }
    const bool timedOut = now - m_leave.sinceMs > 10000.0;
    // v0.18.7 (the user, 2026-10-22: "stop matinees at once"): playing matinees don't get the 10 s wait; they are stopped
    // below straight away. The other waits (loading, a possession change, streaming) still get up to 10 s.
    const bool matinee = wait.rfind("matinee", 0) == 0;
    if (!wait.empty() && !timedOut && !matinee) {
        if (wait != m_leave.waitingFor) { m_leave.waitingFor = wait; Log("SaveSync: main menu waits: " + wait); }
        return;
    }
    // v0.18.6 (WORKLIST_2026-10-21 T1.1, the 16:56:39 freeze: forced after 10 s while promar_enemy_radio1's
    // SeqAct_Interp_3 played): never travel with a matinee playing. Stop them (their Stop input) and go once they have
    // stopped, 2 s at most. v0.18.7: at once, and again every 0.5 s for one a stopped one started.
    if (matinee) {
        if (m_leave.stoppedMs <= 0) {
            m_leave.stoppedMs = m_leave.restopMs = now;
            const int n = CutsceneWatch::Get().StopAllPlaying();
            Log("SaveSync: main menu: " + wait + ": stopped " + std::to_string(n) + " matinee(s) first; going once they have stopped");
            return;
        }
        if (now - m_leave.stoppedMs < 2000.0) {
            if (now - m_leave.restopMs >= 500.0) {
                m_leave.restopMs = now;
                const int n = CutsceneWatch::Get().StopAllPlaying(true);    // v0.18.105 (S1): the native Stop() now
                if (n) Log("SaveSync: main menu: stopped " + std::to_string(n) + " more matinee(s) (" + wait + ")");
            }
            return;
        }
        Log("SaveSync: going to the main menu: " + wait + " 2 s after its Stop");
    } else if (!wait.empty()) {
        Log("SaveSync: going to the main menu after 10 s although " + wait);
    }
    const LeaveMenu l = m_leave;
    m_leave = LeaveMenu{};
    eb.ReturnToMainMenu(l.why, l.force);
}

// v0.11.0: a load that waited for the main menu runs 2 s after the menu is up (60 s at most).
void SaveSync::MenuLoadTick(double now) {
    if (!m_menuLoad.pending) return;
    if (now - m_menuLoad.sinceMs > 60000.0) {
        m_menuLoad.pending = false;
        Log("SaveSync: the main menu never came up for loading " + m_menuLoad.file + "; load it from Load Game");
        GameState::Get().SetStatus(m_menuLoad.why + " Load " + m_menuLoad.file + " from Load Game.");
        return;
    }
    EngineBridge& eb = EngineBridge::Get();
    if (!SameNoCase(eb.MapName(), "EntryMenu")) { m_menuLoad.menuSinceMs = 0; return; }
    // v0.18.20 (Q2): another main menu world (000330: a second one 2.6 s after the first) starts the 2 s again
    if (m_menuLoad.menuSinceMs > 0 && m_menuLoad.menuEpoch != eb.WorldEpoch()) {
        Log("SaveSync: another main menu world came up; loading " + m_menuLoad.file + " 2 s into it");
        m_menuLoad.menuSinceMs = 0;
    }
    if (m_menuLoad.menuSinceMs <= 0) { m_menuLoad.menuSinceMs = now; m_menuLoad.menuEpoch = eb.WorldEpoch(); }
    if (now - m_menuLoad.menuSinceMs < 2000.0) return;
    const MenuLoad l = m_menuLoad;
    m_menuLoad.pending = false;
    LoadNow(l.career, l.file, l.why, l.tries);
}

// v0.18.20 (Q2): did the load from the main menu start a world? A new main menu world after it, or the same menu world
// 30 s later, means the game dropped it (000330); it goes again on the menu now up, 2 s into it.
void SaveSync::LoadCheckTick(double now) {
    if (!m_loadCheck.active || m_menuLoad.pending) return;
    EngineBridge& eb = EngineBridge::Get();
    const std::string& map = eb.MapName();
    const char* dropped = nullptr;
    if (eb.WorldEpoch() != m_loadCheck.epoch) {
        if (map.empty() || map == "None") return;                                     // the new world's map isn't known yet
        if (!SameNoCase(map, "EntryMenu")) { m_loadCheck.active = false; return; }   // the load started its world
        dropped = "another main menu world came up after it";
    } else if (now - m_loadCheck.atMs > 30000.0 && SameNoCase(map, "EntryMenu")) {
        dropped = "no new world 30 s later";
    } else {
        return;
    }
    const LoadCheck c = m_loadCheck;
    m_loadCheck.active = false;
    if (c.tries >= 2) {
        Log("SaveSync: the game dropped the load of " + c.career + "/" + c.file + " (" + dropped + ") 3 times; load it from Load Game");
        GameState::Get().SetStatus(c.why + " " + c.file + " didn't load: load it from Load Game.");
        return;
    }
    // v0.18.84 (6 Nov session, problem 2: at 22:36 the game dropped the host's AutoSave three times as a type-2 load, and the
    // host's manual save of the same 77143 bytes loaded at once as type 0): a dropped autosave, chapter or quick save is
    // copied into a free manual slot of its career here, and that is what the next try loads
    std::string file = c.file;
    if (!(file.size() == 14 && _strnicmp(file.c_str(), "Save_", 5) == 0)) {
        const std::wstring root = SaveRoot();
        const std::wstring dir = root.empty() ? std::wstring() : root + L"\\" + Widen(LocalCareer(c.career));
        int top = 0;
        WIN32_FIND_DATAW fd;
        HANDLE h = dir.empty() ? INVALID_HANDLE_VALUE : FindFirstFileW((dir + L"\\Save_*.pcsav").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do { const int n = _wtoi(fd.cFileName + 5); if (n > top) top = n; } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
        char name[32];
        snprintf(name, sizeof(name), "Save_%04d.pcsav", top + 1);
        if (!dir.empty() && top + 1 <= 9999 && CopyFileW((dir + L"\\" + Widen(c.file)).c_str(), (dir + L"\\" + Widen(name)).c_str(), TRUE)) {
            Log("SaveSync: the game dropped the load of " + c.career + "/" + c.file + " (" + dropped + "); copied it to " + name +
                " (a manual slot) and loading that (try " + std::to_string(c.tries + 2) + " of 3)");
            file = name;
        } else {
            Log("SaveSync: couldn't copy " + c.file + " to a manual slot (" + name + ", error " + std::to_string(GetLastError()) + ")");
        }
    }
    if (file == c.file)
        Log("SaveSync: the game dropped the load of " + c.career + "/" + c.file + " (" + dropped + "); loading it again (try " +
            std::to_string(c.tries + 2) + " of 3)");
    m_menuLoad = MenuLoad{ true, c.career, file, c.why, now, 0, 0, c.tries + 1 };
}

// Host side of the same feature: make a fresh save the client can load. Retried until the game
// allows saving (not in combat or a cutscene) or any save gets written (autosave included).
void SaveSync::HostRequestSave(const std::string& why) {
    if (!NetManager::Get().IsHost()) return;
    // v0.18.15 (WORKLIST_2026-10-25 L7: at the Citadel arrival the game wrote ChapterSave.pcsav 6 s after the map change, then
    // the mod waited 6 min on "can't save for clients yet (game mode 8)" for a save of its own): after a travel, a save the
    // game itself wrote in this map within the last minute is the clients' save; it goes out again now
    if (why.rfind("travel", 0) == 0) {
        HostSaveInfo newest = NewestSaveOnDisk();
        if (newest.valid && newest.ageSeconds <= 60 && newest.ageSeconds * 1000.0 < EngineBridge::Get().MsSinceWorldStart()) {
            newest.fromEngine = true;
            m_diskSave = newest;   // v0.18.84 (problem 1): a save request sends it, not the engine's older current save
            Log("SaveSync: the game's own " + newest.career + "/" + newest.file + " was written " + std::to_string(newest.ageSeconds) +
                " s ago in this map; it is the save for clients (" + why + ")");
            if (AnnounceSave(newest, SaveChangeKind::Saved)) {
                if (newest.writeTime > m_lastWriteTime) m_lastWriteTime = newest.writeTime;
                m_saveWanted = false;
                return;
            }
        }
    }
    if (!m_saveWanted) { Log("SaveSync: will save for clients (" + why + ")"); m_saveWaitChatCause.clear(); }
    m_saveWanted = true;
    m_saveWhy = why;
    m_saveWantedSinceMs = EngineBridge::NowMs();
    m_saveWantedWrite = m_lastWriteTime;
    m_saveReasonLogged.clear();
    m_menuWaitTold = nullptr;   // v0.15.0
    m_joinHoldChecked = false;  // v0.18.17 (M5.1): the first check of a new request is logged either way
    m_joinHoldNearLogged = false;
    m_sceneHoldMs = 0;
}

void SaveSync::HostSaveRequestTick(double now) {
    if (!m_saveWanted) { m_joinHold = false; return; }
    if (m_lastWriteTime != m_saveWantedWrite) {           // a save went out (ours, an autosave...)
        m_saveWanted = false;
        m_joinHold = false;
        Log("SaveSync: saved for clients (" + m_saveWhy + ")");
        return;
    }
    // v0.15.0 (3-player session: the host sat 12 min at the main menu, then created a new character; the clients'
    // save never came): the 10 minutes only count in a game. At the main menu or in character creation the clients
    // are told what the host is doing and keep waiting.
    {
        EngineBridge& eb = EngineBridge::Get();
        const std::string& map = eb.MapName();
        const char* where = SameNoCase(map, "EntryMenu") ? "is at the main menu"
                          : SameNoCase(map, "BioP_Char") ? "is creating a character" : nullptr;
        if (where || !eb.InGame()) {
            m_saveWantedSinceMs = now;
            if (where && m_menuWaitTold != where) {
                m_menuWaitTold = where;
                Log(std::string("SaveSync: the host ") + where + "; clients keep waiting for its save (" + m_saveWhy + ")");
                if (NetManager::Get().ConnectedClientCount() > 0)
                    CoopHud::Get().SendChat(std::string("[co-op] The host ") + where + ". Keep waiting: your game loads the host's save once the host is in the game.", false);
            }
            return;
        }
    }
    if (now - m_saveWantedSinceMs > 600000.0) {
        m_saveWanted = false;
        if (m_joinHold) Log("SaveSync: the joining player stops waiting; it loads our last save");
        m_joinHold = false;
        Log("SaveSync: gave up saving for clients after 10 min in the game (" + m_saveWhy + ")");
        return;
    }
    if (now - m_lastSaveAttemptMs < 3000.0) return;
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.InGame() || !eb.WorldSettled()) return;
    m_lastSaveAttemptMs = now;
    std::string reason;
    if (!eb.CanSave(&reason)) {
        // v0.18.4 (WORKLIST_2026-10-20d S8: the mission start's save waited 1.5 min on "Cannot save at this time", the
        // Citadel arrival's 5 min, and the clients only saw "waiting"): CanSave gives one text for several causes; name the
        // one that holds here and tell the waiting players, at once and then every minute. The game's own rule stays
        // (a save inside a scripted scene would load into a broken scene).
        UObject* pc = eb.PC();
        const int mode = eb.CurrentGameMode();
        // v0.21.20 (ME3 demo 30 Nov, item 2: the chat line was cut at 127 bytes): short causes; the line below fits the field
        const char* cause = pc && (Field<uint32_t>(pc, Sdk::BioPC_Flags_DA0) & Sdk::BioPC_bKismetNoSave) ? "the level's script blocks it"
                          : mode != 0 ? "a screen, talk or cutscene"
                          : reason.find("combat") != std::string::npos ? "in combat"
                          : "Shepard is busy";
        if (reason != m_saveReasonLogged) {
            m_saveReasonLogged = reason;
            Log("SaveSync: can't save for clients yet: " + (reason.empty() ? std::string("(no reason given)") : reason) + " (" + cause +
                ", game mode " + std::to_string(mode) + ")");
        }
        // C8 (WORKLIST_2026-10-22b: the turret scene's block was said 6 times in 6 min): once per cause, again only
        // when the cause changes (a new save request starts over)
        // v0.21.20 (ME3 demo 30 Nov, item 2: the line stayed up 87 s over the mission intro): nobody waits for the mission's
        // save when every player launched through its own intro; the line is for players who wait (a join, a travel, no intro)
        bool someoneWaits = m_saveWhy.rfind("mission ", 0) != 0;
        // v0.21.178 (004113): a fight that starts on a hub's own map (the arena): the players are on that map already
        const bool hubFight = !someoneWaits && WalkBodies::IsBodyMap(eb.MapName());
        const bool sameSave = !someoneWaits && m_toldLoadEpoch != 0 && m_toldLoadEpoch == eb.WorldEpoch();   // v0.21.188 (E4229-2)
        for (uint8_t s = 1; s < kMaxPlayers && !someoneWaits && !hubFight && !sameSave; ++s)
            if (NetManager::Get().IsSlotReady(s) && !MissionIntro::Get().SlotLaunchedWithIntro(s)) someoneWaits = true;
        if (cause != m_saveWaitChatCause && NetManager::Get().ConnectedClientCount() > 0) {
            m_saveWaitChatCause = cause;
            m_saveWaitChatMs = now;
            if (someoneWaits)
                CoopHud::Get().SendChat(std::string("[co-op] The host can't save for you yet (") + cause + "). It saves as soon as it can.", false);
            else
                Log(std::string("SaveSync: no wait line to the clients: ") + (hubFight ? "the fight is on the map they are on (" : sameSave ? "they load the save we loaded (" : "every player launched through its own intro (") + m_saveWhy + ")");
        }
        // v0.18.17 (M5.1): a joining player waits for this save rather than load a last save made in another part of the map
        // v0.18.21 (S3): and the players who follow us after a travel (our last save is on the map we left)
        const bool travel = m_saveWhy.rfind("travel", 0) == 0;
        if (travel || (m_saveWhy.size() > 7 && m_saveWhy.compare(m_saveWhy.size() - 7, 7, " joined") == 0)) {
            // v0.21.229 (E4496-1): where a just loaded save was made is noted 3 s after the world settles: "not known" until then isn't "elsewhere"
            if (!m_spotDone) { m_lastSaveAttemptMs = now - 2000.0; return; }
            std::string where;
            const bool elsewhere = LastSaveElsewhere(GetHostSaveInfo(), where);
            // v0.18.20 (WORKLIST_2026-10-26b Q1, 000330: the Liara talk took Shepard from 2945 to 1251 units of the save
            // spot, the hold let go and the joiner loaded the old save): once a joiner waits, it waits for this save
            // (until a save goes out or the 10 minutes are up), whatever later checks say
            const bool hold = elsewhere || m_joinHold;
            if (hold != m_joinHold || !m_joinHoldChecked)
                Log(std::string("SaveSync: ") + (hold ? std::string(travel ? "the players who follow us wait for our save (" + m_saveWhy + "): our last save "
                                                                              : "the joining player waits for our save: our last save ") + where
                                                     : "our last save " + where + (travel ? "; the players who follow us may load it" : "; the joining player may load it")));
            else if (hold && !elsewhere && !m_joinHoldNearLogged) {
                m_joinHoldNearLogged = true;
                Log("SaveSync: our last save " + where + (travel ? "; the players who follow us already wait" : "; the joining player already waits") + ", so they keep waiting for our save");
            }
            m_joinHold = hold;
            m_joinHoldChecked = true;
        }
        return;
    }
    // v0.21.229 (E4496-2): the game allows saving in a talk's closing shot, but the story's "done" step comes after it
    if (CutsceneWatch::Get().HostSceneJustPlayed(now)) {
        if (m_sceneHoldMs <= 0) { m_sceneHoldMs = now; Log("SaveSync: the save for clients waits until our cutscene is over (" + m_saveWhy + ")"); }
        if (now - m_sceneHoldMs < 20000.0) { m_lastSaveAttemptMs = now - 2000.0; return; }
        Log("SaveSync: our cutscene goes on after 20 s; saving for clients now");
    }
    m_sceneHoldMs = 0;
    eb.QuickSave();
    m_saveWantedWrite = m_lastWriteTime;                  // wait for the disk watch to see the write
    m_lastSaveAttemptMs = now + 7000.0;                   // ~3 s until it is announced: don't save twice
}

// ===========================================================================
// Client: no own saves, no own loads (v0.6.0, roadmap stage 1 item 2)
// ===========================================================================
// TLK string CanSave shows for the "can't save now" cases (BioPlayerController.CanSave uses it for a
// non-player pawn and for game modes that forbid saving). Its text is logged on first use.
static constexpr int32_t kCoopNoSaveReasonStrRef = 168056;

void SaveSync::ClientNoSaveTick() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    if (!pc || !eb.IsA(pc, "BioPlayerController")) return;
    if (pc != m_noSavePC) {                               // new world, new controller: remember the game's values
        m_noSavePC = pc;
        m_noSaveOrig = (Field<uint32_t>(pc, Sdk::BioPC_Flags_DA0) & Sdk::BioPC_bKismetNoSave) != 0;
        m_noSaveOrigReason = Field<int32_t>(pc, Sdk::BioPC_KismetNoSaveReason);
        m_noSaveLogged = false;
    }
    Field<uint32_t>(pc, Sdk::BioPC_Flags_DA0) |= Sdk::BioPC_bKismetNoSave;
    Field<int32_t>(pc, Sdk::BioPC_KismetNoSaveReason) = kCoopNoSaveReasonStrRef;
    if (!m_noSaveLogged && eb.WorldSettled()) {
        m_noSaveLogged = true;
        std::string why;
        const bool can = eb.CanSave(&why);
        Log(std::string("SaveSync: saving is off while connected to a host (CanSave -> ") + (can ? "yes?!" : "no") +
            ", reason '" + why + "')");
    }
}

void SaveSync::RestoreNoSave() {
    if (!m_noSavePC) return;
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = static_cast<UObject*>(m_noSavePC);
    m_noSavePC = nullptr;
    if (pc != eb.PC() || eb.IsPendingKill(pc)) return;   // that world is gone; the new one never had it
    uint32_t& f = Field<uint32_t>(pc, Sdk::BioPC_Flags_DA0);
    f = m_noSaveOrig ? (f | Sdk::BioPC_bKismetNoSave) : (f & ~Sdk::BioPC_bKismetNoSave);
    Field<int32_t>(pc, Sdk::BioPC_KismetNoSaveReason) = m_noSaveOrigReason;
    Log("SaveSync: saving allowed again (left the session)");
}

void SaveSync::ExpectWorldChange(const std::string& why) {
    m_expectUntilMs = EngineBridge::NowMs() + 120000.0;
    m_expectWhy = why;
}

// QuickLoad and the Load menu go through SFXEngine.QueueSaveGameCommand from script (not
// interceptable). Instead, once each new world settles, compare it with the last one: a different
// save file (or the same map reloaded, or a load from the main menu) that the mod didn't start is the
// player's own load, and the client goes back to the host's save. Same save on another map = travel.
void SaveSync::ClientWorldWatch(double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (eb.WorldEpoch() != m_watchEpoch) { m_watchEpoch = eb.WorldEpoch(); m_watchSettledThisEpoch = false; }
    if (m_watchSettledThisEpoch || !eb.WorldSettled()) return;
    m_watchSettledThisEpoch = true;
    const std::string map = eb.MapName();
    const std::string save = eb.CurrentSaveFilename();
    if (SameNoCase(map, "EntryMenu")) { m_watchMap = map; return; }
    const bool expected = now < m_expectUntilMs;
    if (!m_watchBaselined || expected) {
        if (expected) Log("SaveSync: world change expected (" + m_expectWhy + "): " + map);
        // H2.4 (WORKLIST_2026-10-22b): the status line said "Loading <file>..." after the load had settled
        if (expected && m_expectWhy.rfind("loading the host's save", 0) == 0 && m_client.known)
            GameState::Get().SetStatus("Playing the host's save (" + (m_loadingFile.empty() ? m_client.file : m_loadingFile) + ").");   // v0.18.20 (Q2.3)
        m_expectUntilMs = 0;
        m_watchBaselined = true;
        m_watchMap = map;
        m_watchSave = save;
        return;
    }
    const bool newSave = !save.empty() && !SameNoCase(save, m_watchSave);
    const bool fromMenu = SameNoCase(m_watchMap, "EntryMenu");
    const bool sameMapReload = SameNoCase(map, m_watchMap);
    if (newSave || fromMenu || sameMapReload) {
        Log("SaveSync: the client loaded a save the mod didn't start ('" + save + "' on " + map +
            (newSave ? ", different save" : fromMenu ? ", from the main menu" : ", same map reloaded") + "); resyncing with the host");
        GameState::Get().SetStatus("You loaded your own save; resyncing with the host...");
        RequestHostSave(true);
    } else {
        Log("SaveSync: world changed to " + map + " (travel, same save)");
    }
    m_watchMap = map;
    m_watchSave = save;
}

void SaveSync::ClientTick() {
    if (!m_client.known) return;
    std::wstring career, file;
    const std::string mine = EngineBridge::Get().CurrentSaveFilename();
    m_client.loadedHere = !mine.empty() && SplitEngineSaveName(mine, career, file) &&
                          SameNoCase(Narrow(career), LocalCareer(m_client.career)) && SameNoCase(Narrow(file), m_client.file);
}

HostSaveInfo SaveSync::GetHostSaveInfo() {
    HostSaveInfo engine = EngineSaveInfo();
    // A save the host wrote after loading (announced by HostTick) is newer than the engine's.
    if (m_diskSave.valid) {
        uint32_t size = 0; FILETIME mt{};
        if (StatFile(m_diskSave.fullPath, size, mt)) {
            HostSaveInfo disk = m_diskSave;
            disk.sizeBytes = size;
            disk.ageSeconds = AgeSeconds(mt);
            disk.writeTime = (static_cast<uint64_t>(mt.dwHighDateTime) << 32) | mt.dwLowDateTime;
            disk.fromEngine = true;          // the host's own latest save, not a guess
            if (!engine.valid || disk.writeTime >= engine.writeTime) return disk;
        }
    }
    return engine;
}

HostSaveInfo SaveSync::EngineSaveInfo() {
    HostSaveInfo info;
    const std::wstring root = SaveRoot();
    if (root.empty()) return info;

    // 1. The save the engine says is current. Filename may be a bare name or a path.
    std::string engineName = EngineBridge::Get().CurrentSaveFilename();
    std::wstring career, file;
    if (!engineName.empty() && SplitEngineSaveName(engineName, career, file)) {
        {
            std::wstring full = root + L"\\" + career + L"\\" + file;
            uint32_t size = 0; FILETIME mt{};
            if (StatFile(full, size, mt)) {
                info.valid = true;
                info.fromEngine = true;
                info.career = Narrow(career);
                info.file = Narrow(full.substr(full.find_last_of(L'\\') + 1));
                info.fullPath = full;
                info.sizeBytes = size;
                info.ageSeconds = AgeSeconds(mt);
                info.writeTime = (static_cast<uint64_t>(mt.dwHighDateTime) << 32) | mt.dwLowDateTime;
                return info;
            }
        }
    }

    // 2. Fallback: newest .pcsav across careers (what v0.3.x always did).
    return NewestSaveOnDisk();
}

HostSaveInfo SaveSync::NewestSaveOnDisk() {
    struct Timed { double t0 = EngineBridge::NowMs(); ~Timed() { EngineBridge::Get().Trace().Part("looking through the save folders", EngineBridge::NowMs() - t0); } } timed;
    HostSaveInfo info;
    const std::wstring root = SaveRoot();
    if (root.empty()) return info;
    WIN32_FIND_DATAW fc;
    HANDLE hc = FindFirstFileW((root + L"\\*").c_str(), &fc);
    if (hc == INVALID_HANDLE_VALUE) return info;
    FILETIME newest{ 0, 0 };
    do {
        if (!(fc.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fc.cFileName[0] == L'.') continue;
        // Two copies on one PC: slot 2+ skips received co-op careers; slot 1 (every normal PC) keeps them, so a
        // host playing a Coop_<career> campaign still announces its saves.
        if (GetCoopSlot() > 1 && _wcsnicmp(fc.cFileName, L"Coop_", 5) == 0) continue;
        std::wstring careerDir = root + L"\\" + fc.cFileName;
        WIN32_FIND_DATAW fs;
        HANDLE hs = FindFirstFileW((careerDir + L"\\*.pcsav").c_str(), &fs);
        if (hs == INVALID_HANDLE_VALUE) continue;
        do {
            if (fs.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            if (CompareFileTime(&fs.ftLastWriteTime, &newest) > 0 && fs.nFileSizeHigh == 0 && fs.nFileSizeLow > 0) {
                newest = fs.ftLastWriteTime;
                info.valid = true;
                info.fromEngine = false;
                info.career = Narrow(fc.cFileName);
                info.file = Narrow(fs.cFileName);
                info.fullPath = careerDir + L"\\" + fs.cFileName;
                info.sizeBytes = fs.nFileSizeLow;
                info.ageSeconds = AgeSeconds(fs.ftLastWriteTime);
                info.writeTime = (static_cast<uint64_t>(fs.ftLastWriteTime.dwHighDateTime) << 32) | fs.ftLastWriteTime.dwLowDateTime;
            }
        } while (FindNextFileW(hs, &fs));
        FindClose(hs);
    } while (FindNextFileW(hc, &fc));
    FindClose(hc);
    return info;
}

// v0.18.17 (M5.1): where the host's world was when `info` was saved or loaded.
void SaveSync::RecordSpot(const HostSaveInfo& info, const char* why) {
    if (!info.valid) return;
    m_spot.valid = true;
    m_spot.path = info.fullPath;
    m_spot.writeTime = info.writeTime;
    m_spot.map = EngineBridge::Get().MapName();
    m_spot.why = why;
    m_spot.levels = WorldSync::Get().VisibleLevelList();
    EngineBridge& eb = EngineBridge::Get();
    m_spot.haveAt = eb.PlayerPawn() != nullptr;
    if (m_spot.haveAt) { const FVector at = eb.Location(eb.PlayerPawn()); m_spot.atX = at.X; m_spot.atY = at.Y; m_spot.atZ = at.Z; }
}

// A new world that came from a load (another save, or the same map again) is where the engine's save was made; a travel
// (same save, another map) isn't, and keeps the spot it had. 3 s after the world settles, when its first levels are shown.
void SaveSync::SpotWorldTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (eb.WorldEpoch() != m_spotEpoch) { m_spotEpoch = eb.WorldEpoch(); m_spotSettledMs = 0; m_spotDone = false; m_alwaysVisible.clear(); m_alwaysSampled = false; }
    if (!eb.InGame() || !eb.WorldSettled()) return;
    const std::string map = eb.MapName();
    if (map.empty() || map == "None" || SameNoCase(map, "EntryMenu") || SameNoCase(map, "BioP_Char")) return;
    // v0.18.18 (N1): the levels shown in every sample of this world so far
    if (m_spotSettledMs > 0 && now - m_spotSettledMs >= 3000.0 && now - m_alwaysSampleMs >= 5000.0) {
        m_alwaysSampleMs = now;
        const std::vector<std::string> vis = WorldSync::Get().VisibleLevelList();
        if (!m_alwaysSampled) { m_alwaysVisible = vis; m_alwaysSampled = true; }
        else {
            std::vector<std::string> keep;
            for (const std::string& a : m_alwaysVisible)
                for (const std::string& v : vis) if (SameNoCase(a, v)) { keep.push_back(a); break; }
            m_alwaysVisible.swap(keep);
        }
    }
    if (m_spotDone) return;
    if (m_spotSettledMs <= 0) { m_spotSettledMs = now; return; }
    if (now - m_spotSettledMs < 3000.0) return;
    m_spotDone = true;
    const void* obj = eb.CurrentSaveGame();
    const std::string name = obj ? eb.CurrentSaveFilename() : std::string();
    const bool loaded = m_spotLastMap.empty() || obj != m_spotSaveObj || name != m_spotSaveName || SameNoCase(map, m_spotLastMap);
    m_spotSaveObj = obj;
    m_spotSaveName = name;
    m_spotLastMap = map;
    if (!loaded) return;
    const HostSaveInfo info = EngineSaveInfo();
    if (info.valid && info.fromEngine) RecordSpot(info, "loaded");
}

// v0.18.19 (P1): within kSpotNearUnits of the save spot a joiner may load the save whatever the levels say; with no
// changing level shown, over kSpotFarUnits is elsewhere
// v0.18.20 (Q1): 1000, was 1500 (000330: the talk after the Liara intro, far from the elevator save, came within 1251)
static constexpr float kSpotNearUnits = 1000.0f;
static constexpr float kSpotFarUnits = 5000.0f;

bool SaveSync::LastSaveElsewhere(const HostSaveInfo& info, std::string& why) {
    if (!info.valid) { why = "(none) can't be sent anyway"; return false; }
    if (!m_spot.valid || m_spot.path != info.fullPath || m_spot.writeTime != info.writeTime) {
        why = info.file + " wasn't saved or loaded in this game here, so where it was made isn't known";
        return true;
    }
    const std::string map = EngineBridge::Get().MapName();
    if (!SameNoCase(map, m_spot.map)) { why = info.file + " was made on " + m_spot.map + " (we are on " + map + ")"; return true; }
    // v0.18.18 (N1): only the levels that came and went in this world count (the ones shown in every sample are left out);
    // with none of those shown now, Shepard's distance from where the save was made decides (over 50 m: elsewhere).
    // v0.18.19 (P1): Shepard within 10 m (v0.18.20; 15 m before) of the spot is where the save was made, whatever the levels say (000326: the
    // airlock talk streamed 2 levels in and the save's 1 out while Shepard stood 39 units from the spot)
    auto always = [&](const std::string& n) {
        for (const std::string& a : m_alwaysVisible) if (SameNoCase(a, n)) return true;
        return false;
    };
    std::vector<std::string> now;
    for (const std::string& n : WorldSync::Get().VisibleLevelList()) if (!always(n)) now.push_back(n);
    int shared = 0, spotCount = 0;
    for (const std::string& o : m_spot.levels) if (!always(o)) ++spotCount;
    for (const std::string& n : now)
        for (const std::string& o : m_spot.levels) if (SameNoCase(n, o)) { ++shared; break; }
    EngineBridge& eb = EngineBridge::Get();
    float dist = -1.0f;
    if (m_spot.haveAt && eb.PlayerPawn()) dist = (eb.Location(eb.PlayerPawn()) - FVector(m_spot.atX, m_spot.atY, m_spot.atZ)).Size();
    char tail[200];
    snprintf(tail, sizeof(tail), " showed %d of the %d changing levels shown now (%d of its own; %d always shown left out); Shepard is %.0f units from where it was made",
             shared, static_cast<int>(now.size()), spotCount, static_cast<int>(m_alwaysVisible.size()), dist);
    why = info.file + " (" + m_spot.why + " here)" + tail;
    if (dist >= 0.0f && dist <= kSpotNearUnits) { why += " (near enough: the levels don't count)"; return false; }
    if (!now.empty()) return shared * 2 < static_cast<int>(now.size());
    return dist > kSpotFarUnits;
}

void SaveSync::HostMenuStateTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    const std::string& map = eb.MapName();
    const uint8_t where = SameNoCase(map, "EntryMenu") ? HostMenuWhere::MainMenu : SameNoCase(map, "BioP_Char") ? HostMenuWhere::CharacterCreation
                        : m_joinHold ? HostMenuWhere::CantSaveHere : HostMenuWhere::InGame;   // v0.18.17 (M5.1)
    if (where == m_sentWhere && (where == HostMenuWhere::InGame || now - m_whereSentMs < 5000.0)) return;
    if (NetManager::Get().ConnectedClientCount() == 0) { m_sentWhere = 0xFF; return; }
    if (where != m_sentWhere) Log(std::string("SaveSync: told the clients the host is ") + (where == HostMenuWhere::MainMenu ? "at the main menu" :
                                  where == HostMenuWhere::CharacterCreation ? "creating a character" :
                                  where == HostMenuWhere::CantSaveHere ? "in a game where it can't save for them yet (a joiner waits)" : "in a game"));
    m_sentWhere = where;
    m_whereSentMs = now;
    HostMenuStatePacket p{};
    p.where = where;
    NetManager::Get().Broadcast(CH_LOBBY, p, true);
}

void SaveSync::OnPlayerJoined(uint8_t slot) {
    m_sentWhere = 0xFF;                                   // the next tick sends it to everyone, the new player included
    (void)slot;
}

void SaveSync::HandleSaveRequest(uint8_t slot) {
    // v0.18.6 (T2): at the main menu or in character creation the host has no game to send; the client waits for its load.
    {
        const std::string& map = EngineBridge::Get().MapName();
        if (SameNoCase(map, "EntryMenu") || SameNoCase(map, "BioP_Char")) {
            Log("SaveSync: Player " + std::to_string(slot + 1) + " asked for our save, but we are " + (SameNoCase(map, "EntryMenu") ? "at the main menu" :
                "creating a character") + ": nothing sent (they load what we load)");
            m_sentWhere = 0xFF;
            return;
        }
    }
    HostSaveInfo info = GetHostSaveInfo();
    // v0.18.84 (6 Nov session, problem 1: at 22:09 the host announced the game's fresh ChapterSave, then sent the engine's
    // 68 s old AutoSave for the request that followed, three times): the save clients were told about goes out while it is
    // still on disk unchanged and nothing newer was written since
    if (m_lastAnnounced.valid && (!info.valid || _wcsicmp(info.fullPath.c_str(), m_lastAnnounced.fullPath.c_str()) != 0)) {
        uint32_t size = 0; FILETIME mt{};
        if (StatFile(m_lastAnnounced.fullPath, size, mt)) {
            const uint64_t wt = (static_cast<uint64_t>(mt.dwHighDateTime) << 32) | mt.dwLowDateTime;
            // v0.21.49 (002131: the host loaded the older Save_0018, announced it, then sent the 47 s old QuickSave of the join, since that
            // file was newer on disk): the engine's save counts as newer only when it was written after the announcement too
            if (wt == m_lastAnnounced.writeTime && (!info.valid || info.writeTime <= std::max(wt, m_lastAnnounceFt))) {
                Log("SaveSync: a save request: sending the announced " + m_lastAnnounced.career + "/" + m_lastAnnounced.file +
                    (info.valid ? ", not " + info.career + "/" + info.file + " (written before the announcement)" : std::string()));
                info = m_lastAnnounced;
                info.sizeBytes = size;
                info.ageSeconds = AgeSeconds(mt);
                info.fromEngine = true;
            }
        }
    }
    if (!info.valid) {
        Log("SaveSync: no save file found to send");
        return;
    }
    if (info.sizeBytes == 0 || info.sizeBytes > kMaxSaveFileBytes) {
        Log("SaveSync: refusing to send " + info.file + " (size " + std::to_string(info.sizeBytes) + ")");
        return;
    }
    std::ifstream f(info.fullPath.c_str(), std::ios::binary);
    std::vector<uint8_t> buf(sizeof(SaveStateHeaderPacket) + info.sizeBytes);
    if (!f.read(reinterpret_cast<char*>(buf.data() + sizeof(SaveStateHeaderPacket)), info.sizeBytes)) {
        Log("SaveSync: failed to read " + Narrow(info.fullPath));
        return;
    }
    SaveStateHeaderPacket hdr{};
    hdr.totalSizeBytes = info.sizeBytes;
    hdr.crc32 = Crc32(buf.data() + sizeof(SaveStateHeaderPacket), info.sizeBytes);
    CopyToField(hdr.careerFolder, info.career);
    CopyToField(hdr.saveFileName, info.file);
    memcpy(buf.data(), &hdr, sizeof(hdr));
    NetManager::Get().SendRawToSlot(slot, CH_LOBBY, buf.data(), buf.size(), true);
    Log("SaveSync: sent " + info.career + "/" + info.file + " (" + std::to_string(info.sizeBytes) + " bytes, " +
        (info.fromEngine ? "current save" : "newest on disk - engine save unknown") + ", " +
        std::to_string(info.ageSeconds) + " s old) to Player " + std::to_string(slot + 1));
}

void SaveSync::RequestHostSave(bool loadAfterDownload) {
    if (!NetManager::Get().IsClient() || !NetManager::Get().IsHandshaken()) return;
    m_loadAfterDownload = loadAfterDownload;
    m_requestMs = EngineBridge::NowMs();
    NetManager::Get().SendToHost(CH_LOBBY, SaveStateRequestPacket{}, true);
    GameState::Get().SetStatus("Requested the host's save...");
}

void SaveSync::OnHostSaveAdvertised(const std::string& career, const std::string& file, uint32_t size, uint32_t age) {
    if (career.empty() || file.empty()) return;
    if (IsSafePathComponent(career) && IsSafeSaveFileName(file)) {
        m_client.known = true;
        m_client.career = career;
        m_client.file = file;
        m_client.ageSeconds = age;
        m_client.haveCopy = false;          // no CRC in the handshake: unknown until we fetch it
        m_advertSize = size;
        m_advertCrc = 0;
        ClientTick();
    }
    std::string msg = "Host save: " + career + "/" + file + " (" + std::to_string(size / 1024) + " KB, saved " +
                      std::to_string(age / 60) + " min ago).";
    if (age > 600) msg += " Ask the host to save first if that is stale.";
    GameState::Get().SetStatus(msg);
}

void SaveSync::HandleSaveResponse(const uint8_t* data, size_t size) {
    // NetTransport already guaranteed: sender is the authenticated host, size matches header.
    SaveStateHeaderPacket hdr;
    memcpy(&hdr, data, sizeof(hdr));
    const uint8_t* bytes = data + sizeof(SaveStateHeaderPacket);
    const std::string career = SafeString(hdr.careerFolder);
    const std::string file = SafeString(hdr.saveFileName);

    if (!IsSafePathComponent(career) || !IsSafeSaveFileName(file)) {
        Log("SaveSync: REJECTED save with unsafe name '" + career + "/" + file + "'");
        GameState::Get().SetStatus("Rejected a save file with an unsafe name from the host.");
        return;
    }
    if (size != sizeof(SaveStateHeaderPacket) + hdr.totalSizeBytes || Crc32(bytes, hdr.totalSizeBytes) != hdr.crc32) {
        Log("SaveSync: REJECTED save " + file + ": CRC/size mismatch");
        GameState::Get().SetStatus("Host save arrived corrupted; request it again.");
        return;
    }

    const std::wstring root = SaveRoot();
    if (root.empty()) return;
    const std::wstring careerDir = root + L"\\" + Widen(LocalCareer(career));   // v0.6.0: Coop_ folder if set
    const std::wstring target = careerDir + L"\\" + Widen(file);
    SHCreateDirectoryExW(nullptr, careerDir.c_str(), nullptr);

    // Back up anything we are about to overwrite.
    uint32_t existingSize = 0; FILETIME mt{};
    if (StatFile(target, existingSize, mt)) {
        SYSTEMTIME st; GetLocalTime(&st);
        wchar_t stamp[32];
        swprintf(stamp, 32, L"%04u%02u%02u_%02u%02u%02u", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
        std::wstring backupDir = root + L"_CoopBackups\\" + Widen(LocalCareer(career));
        SHCreateDirectoryExW(nullptr, backupDir.c_str(), nullptr);
        std::wstring backup = backupDir + L"\\" + Widen(file) + L"." + stamp + L".bak";
        if (!CopyFileW(target.c_str(), backup.c_str(), FALSE)) {
            Log("SaveSync: could not back up existing " + file + "; not overwriting it");
            GameState::Get().SetStatus("Could not back up your existing save; host save NOT written.");
            return;
        }
        Log("SaveSync: backed up existing save to " + Narrow(backup));
    }

    std::wstring tmp = target + L".coop_tmp";
    {
        std::ofstream out(tmp.c_str(), std::ios::binary | std::ios::trunc);
        if (!out.write(reinterpret_cast<const char*>(bytes), hdr.totalSizeBytes)) {
            Log("SaveSync: write failed for " + Narrow(tmp));
            return;
        }
    }
    if (!MoveFileExW(tmp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        Log("SaveSync: could not move save into place");
        DeleteFileW(tmp.c_str());
        return;
    }

    if (SameNoCase(m_playing, career + "/" + file)) m_playing.clear();   // v0.21.224: what we play is an older one now
    Log("SaveSync: wrote host save " + career + "/" + file + " (" + std::to_string(hdr.totalSizeBytes) + " bytes, CRC ok)");
    if (m_client.known && SameNoCase(career, m_client.career) && SameNoCase(file, m_client.file)) m_client.haveCopy = true;
    if (m_loadAfterDownload) {
        // v0.18.6 (T1.4): the host loaded another save after we asked for this one; that one is on its way.
        if (m_hostLoadMs > m_requestMs && m_client.known && !(SameNoCase(career, m_client.career) && SameNoCase(file, m_client.file))) {
            Log("SaveSync: " + career + "/" + file + " came after the host loaded " + m_client.career + "/" + m_client.file + ": kept here, not loaded");
            return;
        }
        m_loadAfterDownload = false;
        LoadNow(career, file, "Host save received.");
        return;
    }
    // Not "Resume": Resume loads this game's own last save, not this file (stage 3 run 2).
    GameState::Get().SetStatus("Host save received: " + career + "/" + file + ". Load it from Load Game.");
}

} // namespace ME3Coop
