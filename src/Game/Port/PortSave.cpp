#include "PortSave.hpp"

#include <Windows.h>
#include <shlobj.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <vector>

#include "Core/GameInfo.hpp"
#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Util/Validation.hpp"
#include "EngineBridge.hpp"
#include "GameState.hpp"
#include "PortGame.hpp"
#include "PortHud.hpp"
#include "PortSquad.hpp"
#include "PortWorld.hpp"
#if ME_GAME == 1
#include "OpeningLE1.hpp"   // v0.21.405 (src/Game/LE1)
#endif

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
// v0.19.8 (WORKLIST_2026-10-26c E2, run 000342): ME1 keeps its GamerProfile.pcsav in Save\ME1\PROFILE and rewrites it
// right after every save (50 ms after John04_QuickSave there), so the newest .pcsav on disk was the profile and the
// host sent it as its save. It is no career save; neither is anything else of that name.
// v0.21.420 (people session 30 Dec): Save\ME1\Char\Char_NN.pcsav is the look of a created character. The engine names it as its current save from the
// character screen on; it was announced as the host's, and no game can load it. A career's own folder is never just "Char" (its id ends in a number).
bool IsCreatedLook(const std::wstring& career) {
#if ME_GAME == 1
    return _wcsicmp(career.c_str(), L"Char") == 0 || _wcsicmp(career.c_str(), L"Coop_Char") == 0;
#else
    (void)career;
    return false;
#endif
}
#if ME_GAME == 1
bool IsCreatedLookName(const std::string& engineName) {
    std::wstring c, f;
    return SplitEngineSaveName(engineName, c, f) ? IsCreatedLook(c) : _strnicmp(engineName.c_str(), "Char_", 5) == 0;
}
#endif
bool IsCareerSave(const std::wstring& career, const std::wstring& file) {
    return !IsCreatedLook(career) && _wcsicmp(career.c_str(), L"PROFILE") != 0 && _wcsnicmp(file.c_str(), L"GamerProfile", 12) != 0;
}
bool ReadWholeFile(const std::wstring& path, uint32_t size, std::vector<uint8_t>& out) {
    out.resize(size);
    std::ifstream f(path.c_str(), std::ios::binary);
    return f.read(reinterpret_cast<char*>(out.data()), size) && f.gcount() == static_cast<std::streamsize>(size);
}
} // namespace

PortSave& PortSave::Get() {
    static PortSave instance;
    return instance;
}

std::wstring PortSave::SaveRoot() {
    return SaveGameDirectoryW();
}

void PortSave::Initialize() {
    NetManager::Get().RegisterHandler(PacketType::SaveStateRequest, [this](uint8_t slot, const uint8_t*, size_t) {
        if (NetManager::Get().IsHost()) HandleSaveRequest(slot);
    });
    NetManager::Get().RegisterHandler(PacketType::SaveStateResponse, [this](uint8_t, const uint8_t* d, size_t n) {
        if (NetManager::Get().IsClient()) HandleSaveResponse(d, n);
    });
    // v0.19.9 (WORKLIST_2026-10-26d D2; ME3's SaveSync v0.18.6 T2 and v0.18.17 M5.1): where the host is when it isn't
    // simply in a game: at the main menu, creating a character, or where it can't save for a joiner yet.
    NetManager::Get().RegisterHandler(PacketType::HostMenuState, [this](uint8_t, const uint8_t* d, size_t) {
        if (!NetManager::Get().IsClient()) return;
        HostMenuStatePacket p; memcpy(&p, d, sizeof(p));
        const uint8_t where = p.where <= HostMenuWhere::CantSaveHere ? p.where : HostMenuWhere::InGame;
        if (where == m_hostWhere) return;
        m_hostWhere = where;
        const bool cantSave = where == HostMenuWhere::CantSaveHere;
        Log(std::string("PortSave: the host is ") + (where == HostMenuWhere::MainMenu ? "at the main menu" : where == HostMenuWhere::CharacterCreation ?
            "creating a character" : cantSave ? "in a game where it can't save yet, and its last save is from elsewhere" : "in a game again") +
            (where != HostMenuWhere::InGame && m_awaitingSave ? (cantSave ? (m_awaitFellBack ? "; we play from its last save, and its next save still brings us in" : "; we wait for its save") : "; we load when it loads a save") : ""));
        // v0.21.192 (me2-qa 003641): after our fallback load of its last save we play; the host's next save still brings us in, but
        // "you join as soon as it can" is not shown
        if (where != HostMenuWhere::InGame && m_awaitingSave && !(cantSave && m_awaitFellBack))
            GameState::Get().SetStatus(where == HostMenuWhere::MainMenu ? "The host is at the main menu; you load when it loads a save."
                                     : cantSave ? (PortSquad::Get().HostPlaysJoker() ? "The host is playing Joker in the Collectors' attack; you join when that is over."
                                                                                     : "The host's game can't save here yet; you join as soon as it can.")
                                                : "The host is creating a character; you load when it starts the game.");
    });
    NetManager::Get().RegisterHandler(PacketType::HostSaveChanged, [this](uint8_t, const uint8_t* d, size_t) {
        if (!NetManager::Get().IsClient()) return;
        HostSaveChangedPacket p; memcpy(&p, d, sizeof(p));
        HandleSaveChanged(p);
    });
}

void PortSave::Tick() {
    NetManager& net = NetManager::Get();
    if (!net.IsHost()) { m_baselined = false; m_announceTries = 0; m_saveWanted = false; m_seenEpoch = 0; m_reloadPending = false; m_lastWorldMap.clear(); m_sentWhere = 0xFF; m_joinHold = false; }
    if (!net.IsClient()) { m_client = HostSaveStatus{}; m_advertCrc = m_advertSize = 0; m_awaitingSave = false; m_loadAfterDownload = false; m_menuLoad.pending = false; m_loadCheck.active = false; m_leave = LeaveMenu{}; m_hostWhere = HostMenuWhere::InGame; }
    const double now = EngineBridge::NowMs();
#if ME_GAME == 1
    if (!net.IsClient()) LeftCareerTick();                       // v0.21.422
    if (const uint64_t up = EngineBridge::Get().WorldEpoch(); up != m_menuUpEpoch && SameNoCase(EngineBridge::Get().MapName(), "EntryMenu")) { m_menuUpEpoch = up; m_menuUpMs = now; }   // v0.21.429
#endif
    if (!net.IsClient()) SpotWorldTick(now);                     // v0.19.9 (D2): also before hosting
    if (net.IsHost() && net.IsActive()) HostMenuStateTick(now);   // v0.19.9 (D2)
    if (net.IsClient() && net.IsHandshaken()) {
        ClientNoSaveTick();                               // every frame: Kismet can clear the flag
        ClientWorldWatch(now);
        LeaveTick(now);                                   // v0.17.0: before MenuLoadTick (it needs the menu)
        // v0.19.9 (D2, ME3 v0.18.6 T2): the join fallback counts only while the host is in a game it can save in; at its
        // main menu we wait for its load, and while it can't save where its last save isn't (CantSaveHere) for its save.
        if (m_awaitingSave && m_hostWhere != HostMenuWhere::InGame) m_awaitSinceMs = now;
        if (m_awaitingSave && !m_awaitFellBack && m_awaitSinceMs > 0 && now - m_awaitSinceMs > kAwaitFallbackMs) {   // v0.17.0 (P5.2)
            m_awaitFellBack = true;
            Log("PortSave: no new host save after " + std::to_string(static_cast<int>(kAwaitFallbackMs / 1000)) + " s (" + m_awaitWhy +
                "); fetching the host's last save instead");
            GameState::Get().SetStatus("The host can't save right now; loading its last save instead.");
            RequestHostSave(true);
        }
        MenuLoadTick(now);                                // v0.11.0
        LoadCheckTick(now);                               // v0.19.9 (ME3 v0.18.20 Q2)
        JoinWaitTick(now);                                // v0.21.208
#if ME_GAME == 2
        JokerTick(now);
#endif
    } else {
        m_inPlayMs = 0;
        RestoreNoSave();
        m_watchBaselined = false;
        m_watchEpoch = 0;
        m_expectUntilMs = 0;
    }
#if ME_GAME == 1
    if (net.IsHost() && net.IsActive()) OpeningTick(now); else m_opening = Opening{};   // v0.21.405
    if (m_opening.step != OpeningStep::None) return;   // the save, its announcement and our load are OpeningTick's
#endif
    if (!net.IsActive()) return;
    if (now - m_lastPollMs < 1000.0) return;
    m_lastPollMs = now;
    if (net.IsHost()) { HostTick(); HostSaveRequestTick(now); } else ClientTick();
}

#if ME_GAME == 1
void PortSave::ProbeOpening(bool on) {
    m_openingOff = !on;
    Log(std::string("PortSave: probe opening ") + (on ? "on: a new career's opening is saved for waiting players" : "off: players wait for the level's own AutoSave, as before v0.21.405"));
}

// v0.21.422 (E400-1, me1-qa RUNT2 000400: a host back at its main menu sent the career it had left to a waiting client's Get Host Save):
// at the main menu, and where a new career begins, the engine names no save (or only a created character's look). What we played, saved or
// announced before is then another career's. Once per world; a save the host loads from there is named by the engine and taken as before
void PortSave::LeftCareerTick() {
    EngineBridge& eb = EngineBridge::Get();
    if (m_leftEpoch == eb.WorldEpoch()) return;
    const bool menu = SameNoCase(eb.MapName(), "EntryMenu");
    if (!menu && !OpeningLE1::Plays()) return;
    const std::string name = eb.CurrentSaveFilename();
    if (!name.empty() && !IsCreatedLookName(name)) return;   // it names a real save (still, or again): looked at again next tick
    m_leftEpoch = eb.WorldEpoch();
    const HostSaveInfo& had = m_diskSave.valid ? m_diskSave : m_playingFrom;
    if (had.valid) Log(std::string("PortSave: ") + (menu ? "back at the main menu" : "a new career begins") + ": " + had.career + "/" + had.file + " is no longer the save we play from");
    m_playingFrom = HostSaveInfo{};
    m_diskSave = HostSaveInfo{};
    m_savedInfo = HostSaveInfo{};
    m_spot.valid = false;
}

void PortSave::OpeningFail(const std::string& why) {
    Opening& o = m_opening;
    const bool sent = o.step == OpeningStep::Sending || o.step == OpeningStep::Loading;
    Log("PortSave: opening: " + why + (sent ? "; the players have loaded it, so our next save brings them to us" : "; the players wait for the level's own AutoSave, as before"));
    uint32_t size = 0; FILETIME mt{};
    if (!o.path.empty() && StatFile(o.path, size, mt)) {   // a file that came late isn't announced as our save
        const uint64_t w = (static_cast<uint64_t>(mt.dwHighDateTime) << 32) | mt.dwLowDateTime;
        if (w > m_lastWriteTime) m_lastWriteTime = w;
        m_saveWantedWrite = m_lastWriteTime;
    }
    o.step = OpeningStep::None;
    o.doneEpoch = EngineBridge::Get().WorldEpoch();
    if (sent) o.resync = true;
}

void PortSave::OpeningTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();
    Opening& o = m_opening;
    if (o.step == OpeningStep::None) {
        // v0.21.420: whether anybody waits or not, before the game's first save goes into a folder that isn't this career's
        if (m_baselined && o.idEpoch != eb.WorldEpoch() && eb.InGame() && eb.WorldSettled() && eb.PlayerPawn()) {
            o.idEpoch = eb.WorldEpoch();
            if (OpeningLE1::Plays()) {
                const std::string said = OpeningLE1::TakeFreeId(eb.CurrentSaveFilename());
                if (!said.empty()) Log("PortSave: opening: " + said);
            }
        }
        if (m_openingOff || !m_baselined || o.doneEpoch == eb.WorldEpoch() || now < o.checkMs) return;
        o.checkMs = now + 250.0;
        if (!m_saveWanted || net.ConnectedClientCount() == 0 || !eb.InGame() || !eb.WorldSettled() || !eb.PlayerPawn() || !OpeningLE1::Plays() ||
            !PortGame::IsCinematicMode(eb.CurrentGameMode())) { o.filmMs = 0; return; }
        if (o.filmMs <= 0) { o.filmMs = now; return; }
        if (now - o.filmMs < 2000.0) return;   // the film has run for 2 s
        o.doneEpoch = eb.WorldEpoch();         // once per world, whatever comes
        const float at = OpeningLE1::WorldSeconds();
        std::string why;
        if (at > 60.0f) { Log("PortSave: opening: a player waits, but it has run for " + std::to_string(static_cast<int>(at)) + " s: not started over; the player waits for the level's own AutoSave"); return; }
        if (!OpeningLE1::NewCareer(o.career, o.path, why)) { Log("PortSave: opening: not saved for the waiting players: " + why); return; }
        if (!IsSafePathComponent(o.career) || !IsSafeSaveFileName(o.career + "_AutoSave.pcsav")) { Log("PortSave: opening: not saved: the career's name can't be sent"); return; }
        Log("PortSave: opening: " + o.career + " is new and has no save, " + std::to_string(net.ConnectedClientCount()) + " player(s) wait (" + m_saveWhy + "), " +
            std::to_string(static_cast<int>(at)) + " s in: saving, so that all begin the film together");
        o.step = OpeningStep::Saving;
        o.epoch = eb.WorldEpoch();
        o.sinceMs = now;
        o.size = 0;
        o.writeTime = 0;
        if (!OpeningLE1::Save()) OpeningFail("the game didn't take the save call");
        return;
    }
    if (o.step == OpeningStep::Loading) {
        if (eb.WorldEpoch() == o.epoch) {
            if (now - o.sinceMs > 45000.0) OpeningFail("our own load of it started no new world in 45 s");
            return;
        }
        const std::string map = eb.MapName();
        if (map.empty() || map == "None" || !eb.WorldSettled()) {
            if (now - o.sinceMs > 120000.0) OpeningFail("our own load of it didn't settle in 2 min");
            return;
        }
        if (!OpeningLE1::Plays()) { OpeningFail("our load brought us to " + map + ", not into the opening"); return; }
        // the players were sent this load already: HostTick must not announce it as another one
        m_seenEpoch = o.doneEpoch = o.idEpoch = eb.WorldEpoch();
        m_reloadPending = false;
        m_lastWorldMap = map;
        m_lastSaveObj = eb.CurrentSaveGame();
        m_lastSaveName = m_lastSaveObj ? eb.CurrentSaveFilename() : std::string();
        m_announceTries = 0;
        o.step = OpeningStep::None;
        Log("PortSave: opening: we are in it again, " + std::to_string(static_cast<int>(now - o.sinceMs)) + " ms after our load; the players loaded the same save");
        return;
    }
    if (eb.WorldEpoch() != o.epoch) { OpeningFail("our world changed meanwhile"); return; }
    if (o.step == OpeningStep::Saving) {
        if (now < o.checkMs) return;
        o.checkMs = now + 250.0;
        const int done = OpeningLE1::SaveDone();
        uint32_t size = 0; FILETIME mt{};
        const bool there = StatFile(o.path, size, mt) && size > 0;
        const uint64_t w = (static_cast<uint64_t>(mt.dwHighDateTime) << 32) | mt.dwLowDateTime;
        if (done == 0 && now - o.sinceMs > 1000.0) { OpeningFail("the game says the save failed"); return; }
        if (done != 1 || !there || size != o.size || w != o.writeTime) {   // the same size and time twice: written out
            o.size = there ? size : 0;
            o.writeTime = there ? w : 0;
            if (now - o.sinceMs > 10000.0) OpeningFail("no finished save after 10 s");
            return;
        }
        if (size > kMaxSaveFileBytes) { OpeningFail("the save is too large to send"); return; }
        HostSaveInfo info;
        info.valid = info.fromEngine = true;
        info.career = o.career;
        info.file = o.career + "_AutoSave.pcsav";
        info.fullPath = o.path;
        info.sizeBytes = size;
        info.ageSeconds = AgeSeconds(mt);
        info.writeTime = w;
        m_diskSave = info;
        o.sentMs = now;
        if (!AnnounceSave(info, SaveChangeKind::Loaded)) { m_diskSave = HostSaveInfo{}; OpeningFail("the save can't be read"); return; }
        m_lastWriteTime = w;
        m_saveWanted = false;
        m_joinHold = false;
        m_quickSaveMs = 0;
        o.step = OpeningStep::Sending;
        PortHud::Get().SendChat("[co-op] The opening starts over once, so that everyone sees it from the beginning.");
        return;
    }
    // Sending: once every player has asked for the file (3 s at most) we load it as well
    bool all = true;
    double last = o.sentMs;
    for (uint8_t s = 1; s < kMaxPlayers; ++s) {
        if (!net.IsSlotReady(s)) continue;
        if (m_sentMs[s] < o.sentMs) all = false; else last = std::max(last, m_sentMs[s]);
    }
    if (all ? now - last < 300.0 : now - o.sentMs < 3000.0) return;
    if (!all) Log("PortSave: opening: not every player has asked for the save after 3 s; loading it here");
    o.step = OpeningStep::Loading;
    o.sinceMs = now;
    if (!eb.LoadSaveFile(o.career, o.career + "_AutoSave.pcsav")) OpeningFail("our own load of it couldn't start");
}
#endif

// ===========================================================================
// Host: announce save changes
// ===========================================================================
void PortSave::HostTick() {
    EngineBridge& eb = EngineBridge::Get();
    const void* obj = eb.CurrentSaveGame();
    const std::string name = obj ? eb.CurrentSaveFilename() : std::string();
    if (!m_baselined) {
        m_baselined = true;
        m_lastSaveObj = obj;
        m_lastSaveName = name;
        m_diskSave = HostSaveInfo{};
        m_playingFrom = HostSaveInfo{};
        m_engineNameLogged.clear();
        (void)EngineSaveInfo();          // v0.19.8 (E2): remembers the save we play from
        HostSaveInfo newest = NewestSaveOnDisk();
        m_lastWriteTime = newest.valid ? newest.writeTime : 0;
        m_settlingWriteTime = 0;
        Log("PortSave: hosting from engine save '" + name + "'; newest on disk " +
            (newest.valid ? newest.career + "/" + newest.file : std::string("(none)")));
        return;
    }
    // v0.4.8. Stage 3 run 8: when the host died, the game reloaded the mission (a new world on the
    // same map) from its last save, but the engine's current save name didn't change, so nothing
    // was announced and the client kept playing the old world (enemies invisible to it). A new
    // world on the same mission map means the host reloaded: announce the newest save as loaded.
    {
        const std::string mapNow = eb.MapName();
        const uint64_t epoch = eb.WorldEpoch();
        if (epoch != m_seenEpoch) {
            if (m_seenEpoch != 0) {
                m_reloadPending = true;
                m_announcedSinceReload = false;
                m_loadTold = m_loadedAheadMs > 0 && EngineBridge::NowMs() - m_loadedAheadMs < 10000.0;
#if ME_GAME == 2
                FILETIME ft{};
                GetSystemTimeAsFileTime(&ft);
                const float open = eb.WorldInfo() ? Field<float>(eb.WorldInfo(), Sdk::WorldInfo_RealTimeSeconds) : 0.0f;
                m_worldOpenedFt = ((static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime) -
                                  static_cast<uint64_t>(open > 0.0f && open < 60.0f ? open * 1e7f : 0.0f);
                m_autoSavedHere = false;
#endif
            }
#if ME_GAME == 1
            if (m_areaEpoch != 0 && m_areaEpoch == m_seenEpoch) {   // v0.21.424
                m_reloadPending = false;
                m_travelEpoch = epoch;
                FILETIME ft{};
                GetSystemTimeAsFileTime(&ft);
                const float open = eb.WorldInfo() ? Field<float>(eb.WorldInfo(), Sdk::WorldInfo_RealTimeSeconds) : 0.0f;
                m_travelOpenedFt = ((static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime) - static_cast<uint64_t>(open > 0.0f && open < 60.0f ? open * 1e7f : 0.0f);
                Log("PortSave: a new world on the same map by the game's own area transition: not a reload");
                if (NetManager::Get().ConnectedClientCount() > 0) HostRequestSave("the host reached " + m_lastWorldMap + " again");
            }
            m_areaEpoch = 0;
#endif
            m_loadedAheadMs = 0;
            m_seenEpoch = epoch;
        }
        const bool mapKnown = !mapNow.empty() && mapNow != "None";
        if (m_reloadPending && mapKnown && eb.WorldSettled()) {
            m_reloadPending = false;
            if (SameNoCase(mapNow, m_lastWorldMap) && eb.InMission() && !m_announcedSinceReload) {
                HostSaveInfo newest = ReloadedSave();   // v0.21.82 (ME2, R2432-1): was the newest on disk
                if (newest.valid && m_loadTold && newest.career + "/" + newest.file == m_loadedAheadPath) {
                    // E318-2 (me1-qa RUNT2 000318: told at the load's start and again here, the client loaded twice)
                    Log("PortSave: host loaded " + newest.career + "/" + newest.file + " on " + mapNow + ": the clients were told as it began");
                } else if (newest.valid) {
                    newest.fromEngine = true;
                    Log("PortSave: host reloaded " + mapNow + " (death or checkpoint load); clients reload " + newest.career + "/" + newest.file);
                    if (AnnounceSave(newest, SaveChangeKind::Loaded) && newest.writeTime > m_lastWriteTime) m_lastWriteTime = newest.writeTime;
                    m_loadedAheadMs = 0;   // the word for this world, not for a next one: a death right after still gets its own
                }
            } else if (SameNoCase(mapNow, m_lastWorldMap) && !m_announcedSinceReload) {
                // v0.17.0 (P5.1, two-PC 23:16/23:17: the host loaded the save it had just made and nothing was announced:
                // the 20 s since the last announcement hid it). Any new world on the same map is a load.
                // v0.11.1 (two-PC watcher run R2, J10): outside missions a new world on the same map is a
                // load. When the host loads the save it last announced (the one made for a joining
                // client), the engine-save check below sees "already announced" and stays silent, and
                // the client keeps the old world. Announce the engine's save as loaded.
                HostSaveInfo engine = EngineSaveInfo();
#if ME_GAME == 2
                // v0.21.341 (E4747-1, RUNT 004747: after the Collectors' attack the host's game opens the ship as a new world by itself and writes
                // its AutoSave there; since E318-1 that save no longer counted, so the client was sent back to the save from before the attack).
                // A load is followed by no AutoSave before this point (ten loads, RUNT2 000404); the quicksave of E318-1 is older than the world
                const HostSaveInfo disk = NewestSaveOnDisk();
                if (!m_loadTold && (m_autoSavedHere || (disk.valid && SameNoCase(disk.file, "AutoSave.pcsav") && disk.writeTime > m_worldOpenedFt))) {
                    Log("PortSave: the game opened " + mapNow + " anew by itself and saved there (AutoSave): no load, the clients keep their world");
                } else
#endif
                if (engine.valid && m_loadTold && engine.career + "/" + engine.file == m_loadedAheadPath) {
                    Log("PortSave: host loaded " + engine.career + "/" + engine.file + " on " + mapNow + ": the clients were told as it began");
                } else if (engine.valid) {
                    Log("PortSave: host loaded " + engine.career + "/" + engine.file + " on " + mapNow + " (new world); clients reload it");
                    if (AnnounceSave(engine, SaveChangeKind::Loaded)) {
                        m_lastSaveObj = obj;
                        m_lastSaveName = name;
                        if (engine.writeTime > m_lastWriteTime) m_lastWriteTime = engine.writeTime;
                    }
                    m_loadedAheadMs = 0;
                }
            }
        }
        if (mapKnown && !m_reloadPending) m_lastWorldMap = mapNow;
    }

    // v0.4.3: clients follow us into a mission by waiting for our map announcement, then for our
    // first save there. Hold save announcements in a mission map until that announcement has gone
    // out (at most 60 s), so a save written during the load is not taken for a Normandy save.
    const std::string map = eb.MapName();
    (void)map;   // v0.19.0: no hold in the ports (PortWorld announces the host's map before any save there)

    // 1. The engine switched saves (the host loaded one). Its file is the session's save now.
    bool changed = obj != m_lastSaveObj || name != m_lastSaveName;
#if ME_GAME == 1
    if (changed && IsCreatedLookName(name)) {   // v0.21.420
        Log("PortSave: the engine names '" + name + "', a created character's look: a new career, without a save yet");
        m_lastSaveObj = obj;
        m_lastSaveName = name;
        m_announceTries = 0;
        // where a career begins, what we played, saved or announced before is another one's. Later the engine still names the look file while the
        // new career's own saves are on disk (CurrentSaveGame doesn't follow saves)
        if (SameNoCase(map, "EntryMenu") || OpeningLE1::Plays()) {
            m_playingFrom = HostSaveInfo{};
            m_diskSave = HostSaveInfo{};
            m_savedInfo = HostSaveInfo{};
        }
        changed = false;
    }
#endif
    bool engineMissing = false;
    if (changed && !name.empty()) {
        const HostSaveInfo engine = EngineSaveInfo();
        // v0.19.8 (WORKLIST_2026-10-26c E2, run 000342): the engine named a save that isn't on disk as a career save
        // (yet). Before, the 10th try announced the newest file on disk, which was ME1's profile. Now the disk watch
        // below goes on meanwhile (it announces what the game really wrote) and after 10 s the name is let go.
        if (!engine.fromEngine) {
            engineMissing = true;
            if (++m_announceTries >= 10) {
                Log("PortSave: the engine's save '" + name + "' never appeared on disk in 10 s; not announced (the disk watch announces what the game wrote)");
                m_lastSaveObj = obj;
                m_lastSaveName = name;
                m_announceTries = 0;
            }
        }
    }
    if (changed && !name.empty() && !engineMissing) {
        // The engine may name a new save before the file is on disk: retry for a few seconds.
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
    if (changed && !engineMissing) { m_lastSaveObj = obj; m_lastSaveName = name; }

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

bool PortSave::AnnounceHostSave(bool allowFallback) {
    HostSaveInfo info = GetHostSaveInfo();
    if (!info.valid || (!info.fromEngine && !allowFallback)) return false;
    const bool ok = AnnounceSave(info, info.ageSeconds <= 15 ? SaveChangeKind::Saved : SaveChangeKind::Loaded);
    return ok || allowFallback;
}

// v0.21.424 (E4747-1): BioSeqAct_AreaTransition (BioWorldInfo.MoveToArea) opens a new world without a load. To another map the map follow
// brings the clients (PortWorld::HostTick). The end of Noveria opens the map it is in (BIOA_ICE50_13_PLC #155 -> BIOA_ICE00, "Do load instead of
// teleport so that the memory is refreshed"), which HostTick took for a reload: the clients were sent back into an old save
void PortSave::OnAreaTransition(const std::string& area) {
    EngineBridge& eb = EngineBridge::Get();
    const bool same = SameNoCase(area, eb.MapName());
    Log("PortSave: the game goes to " + area + (same ? ", the map we are on: a new world, but no reload" : ""));
    if (same) m_areaEpoch = eb.WorldEpoch();
}

bool PortSave::AnnounceSave(const HostSaveInfo& info, uint8_t kind) {
    if (info.sizeBytes == 0 || info.sizeBytes > kMaxSaveFileBytes) return true;   // HandleSaveRequest refuses it too
    std::vector<uint8_t> bytes;
    if (!ReadWholeFile(info.fullPath, info.sizeBytes, bytes)) return false;
#if ME_GAME == 1
    if (m_opening.resync) {   // v0.21.405
        m_opening.resync = false;
        if (kind == SaveChangeKind::Saved) Log("PortSave: opening: this save is sent as loaded: the players play the opening's save without us");
        kind = SaveChangeKind::Loaded;
    }
    const bool travel = m_travelEpoch != 0 && m_travelEpoch == EngineBridge::Get().WorldEpoch() && info.writeTime > m_travelOpenedFt;   // v0.21.424
    if (travel) {
        m_travelEpoch = 0;
        if (kind == SaveChangeKind::Saved) Log("PortSave: our first save in the new world on the same map is sent as loaded, so that the players come along");
        kind = SaveChangeKind::Loaded;
    }
#endif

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
    m_lastAnnounceMs = EngineBridge::NowMs();
    // E318-1 (me1-qa RUNT2 000318: a QuickSave and a load 0.3 s later; the save was announced while the new world loaded, that counted as the
    // reload's own word, and the client stayed in its old world): only a save announced as loaded tells the clients to load
#if ME_GAME == 2
    if (kind == SaveChangeKind::Saved && m_reloadPending && SameNoCase(info.file, "AutoSave.pcsav") && info.writeTime > m_worldOpenedFt) m_autoSavedHere = true;   // E4747-1
#endif
    if (kind == SaveChangeKind::Loaded) {
        if (m_reloadPending) m_announcedSinceReload = true;
        else { m_loadedAheadPath = info.career + "/" + info.file; m_loadedAheadMs = EngineBridge::NowMs(); }
    }
#if ME_GAME == 1
    if (travel) m_loadedAheadMs = 0;   // no load of ours: a death right after still gets its own word
#endif
    if (p.kind == SaveChangeKind::Saved) {   // v0.21.145
        m_savedInfo = info;
        m_savedEpoch = EngineBridge::Get().WorldEpoch();
        m_savedMap = EngineBridge::Get().MapName();
    }
    RecordSpot(info, p.kind == SaveChangeKind::Saved ? "saved" : "loaded");   // v0.19.9 (D2)
    Log(std::string("PortSave: host ") + (p.kind == SaveChangeKind::Saved ? "saved " : "loaded ") + info.career + "/" +
        info.file + (info.fromEngine ? "" : info.lastKnown ? " (the save we play from; the engine's isn't on disk)" : " (newest on disk - engine save unknown)") + "; announced to clients");
    return true;
}

// ===========================================================================
// Client: react to the host's save
// ===========================================================================
std::string PortSave::LocalCareer(const std::string& hostCareer) {
    if (!GameState::Get().Settings().coopSavesApart.load() || hostCareer.rfind("Coop_", 0) == 0) return hostCareer;
    const std::string mapped = "Coop_" + hostCareer;
    return IsSafePathComponent(mapped) ? mapped : hostCareer;
}

bool PortSave::LocalCopyMatches(const std::string& career, const std::string& file, uint32_t size, uint32_t crc) {
    const std::wstring root = SaveRoot();
    if (root.empty() || crc == 0) return false;
    const std::wstring path = root + L"\\" + Widen(LocalCareer(career)) + L"\\" + Widen(file);
    uint32_t localSize = 0; FILETIME mt{};
    if (!StatFile(path, localSize, mt) || localSize != size) return false;
    std::vector<uint8_t> bytes;
    return ReadWholeFile(path, localSize, bytes) && Crc32(bytes.data(), bytes.size()) == crc;
}

void PortSave::HandleSaveChanged(const HostSaveChangedPacket& p) {
    const std::string career = SafeString(p.careerFolder);
    const std::string file = SafeString(p.saveFileName);
    if (!IsSafePathComponent(career) || !IsSafeSaveFileName(file)) {
        Log("PortSave: ignored host save announcement with unsafe name '" + career + "/" + file + "'");
        return;
    }
    if (!IsCareerSave(Widen(career), Widen(file))) {   // v0.19.8 (E2): never ME1's profile (the host filters it too)
        Log("PortSave: ignored the host's " + career + "/" + file + ": not a career save");
        return;
    }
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
    Log(std::string("PortSave: host ") + (loaded ? "loaded " : "saved ") + what +
        (m_client.haveCopy ? " (identical copy already here)" : ""));
#if ME_GAME == 2
    // v0.21.281 (E-CR3-3): the host's save from the attack on the Normandy would make us Joker too, in a copy of our own
    if (StayOutOfJoker()) {
        if (loaded || m_awaitingSave || !m_missionWait.empty())
            Log("PortSave: the host plays Joker: we don't load " + what + ", we stay on the ordinary Normandy until that is over");
        return;
    }
#endif
    if (!loaded) {
        // Waiting for the host's save (we just joined, or the host started a mission)? This is it.
        // v0.4.3 followed missions this way; v0.4.4 also downloads and loads it by itself.
        const std::string waitMap = m_missionWait;
        if (!waitMap.empty() || m_awaitingSave) {
            const std::string why = !waitMap.empty() ? "the map " + waitMap : m_awaitWhy;
            m_missionWait.clear();
            m_awaitingSave = false;
            Log("PortSave: host's save for " + why + ": " + what);
            FetchAndLoad(career, file, "Host saved for " + why + ".");
            return;
        }
#if ME_GAME == 2
        if (EngineBridge::Get().InGame() && PortSquad::JokerLevelShown() && !PortSquad::Get().HostPlaysJoker() && !m_leave.pending && !m_menuLoad.pending) {
            m_jokerAskedEpoch = EngineBridge::Get().WorldEpoch();   // JokerTick needn't ask
            Log("PortSave: the host's save after its Joker section: we leave our own copy of the attack with it");
            FetchAndLoad(career, file, "The attack is over.");
            return;
        }
#endif
        if (!m_client.loadedHere) GameState::Get().SetStatus("Host saved " + what + ".");
        return;
    }
    // The host loaded a different save: our world mirrors its old one (stage 2: a host load
    // mid-session crashed the client), so leave it. With the file already here, load it at once.
    m_awaitingSave = false;
    m_missionWait.clear();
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
// v0.21.208 (me2-qa 003844: a joiner took the host's last save by the 15 s fallback and played for 4.5 minutes; its wait was still on, so
// the host's first save after the fight sent it to the main menu for a reload): once we have played the host's save for a minute on the
// host's map, that wait is over. A newer wait (the host went to another map, the car chase's end) starts afresh and isn't touched.
void PortSave::JoinWaitTick(double now) {
    if (m_inPlayMs <= 0) return;
    if (EngineBridge::Get().WorldEpoch() != m_inPlayEpoch) { m_inPlayMs = 0; return; }
    if (m_hostWhere != HostMenuWhere::InGame) { m_inPlayMs = now; return; }   // me1-code: while the host can't save and its last save is from elsewhere, its next save still brings us in
    if (now - m_inPlayMs < kJoinWaitEndsMs || !PortWorld::Get().SameMapAsHost()) return;
    m_inPlayMs = 0;
    if (!m_awaitingSave && m_missionWait.empty()) return;
    Log("PortSave: in play on the host's map for " + std::to_string(static_cast<int>(kJoinWaitEndsMs / 1000)) + " s: no longer waiting for the host's save (" +
        (m_awaitingSave ? m_awaitWhy : "the map " + m_missionWait) + "); its next save doesn't reload us");
    m_awaitingSave = false;
    m_missionWait.clear();
}

#if ME_GAME == 2
bool PortSave::StayOutOfJoker() const {
    EngineBridge& eb = EngineBridge::Get();
    return PortSquad::Get().HostPlaysJoker() && eb.InGame() && eb.WorldSettled() && !m_leave.pending && !m_menuLoad.pending &&
           PortGame::IsHubMap(eb.MapName()) && PortWorld::Get().SameMapAsHost() && !PortSquad::JokerLevelShown();
}

// A client that is in the attack itself (it joined during it, or loaded the save before the host's word came): the host's world after it has the same
// map name, so nothing told us to follow. 3 s: the host's Resume ends its section too, for 1.4 s.
void PortSave::JokerTick(double now) {
    if (now - m_jokerCheckMs < 250.0) return;
    m_jokerCheckMs = now;
    EngineBridge& eb = EngineBridge::Get();
    const bool own = eb.InGame() && eb.WorldSettled() && PortSquad::JokerLevelShown();
    PortSquad::Get().SetOwnJoker(own);
    if (!own || PortSquad::Get().HostPlaysJoker() || m_leave.pending || m_menuLoad.pending || !PortWorld::Get().SameMapAsHost()) { m_jokerLeftMs = 0; return; }
    if (m_jokerLeftMs <= 0) { m_jokerLeftMs = now; return; }
    if (now - m_jokerLeftMs < 3000.0 || m_jokerAskedEpoch == eb.WorldEpoch()) return;
    m_jokerAskedEpoch = eb.WorldEpoch();
    Log("PortSave: the host's Joker section is over and we are still in our own copy of the attack: we load the host's next save");
    AwaitHostSave("the attack on the Normandy is over");
}
#endif

void PortSave::AwaitHostSave(const std::string& why, bool fallBack) {
    m_awaitingSave = true;
    m_inPlayMs = 0;
    m_awaitWhy = why;
    m_awaitSinceMs = EngineBridge::NowMs();
    m_awaitFellBack = !fallBack;
    Log("PortSave: waiting for the host's save (" + why + ")");
    GameState::Get().SetStatus("Waiting for the host to save (" + why + "). It downloads and loads by itself. "
                               "If nothing happens, the host may be in combat or a cutscene; or use Diagnostics > Get host save.");
}

void PortSave::FetchAndLoad(const std::string& career, const std::string& file, const std::string& why) {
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
void PortSave::LoadHostFile(const std::string& career, const std::string& file, const std::string& why) {
    if (!IsSafePathComponent(career) || !IsSafeSaveFileName(file)) {
        Log("PortSave: ignored an unsafe save name for " + why + ": '" + career + "/" + file + "'");
        return;
    }
    m_client.known = true;
    m_client.career = career;
    m_client.file = file;
    m_client.haveCopy = false;
    m_advertSize = 0;
    m_advertCrc = 0;
    m_awaitingSave = false;
    m_missionWait.clear();
    Log("PortSave: fetching the host's " + career + "/" + file + " for " + why);
    FetchAndLoad(career, file, "The host is at squad selection (" + why + ").");
}

void PortSave::LoadNow(const std::string& career, const std::string& file, const std::string& why, int tries) {
    if (!GameState::Get().Settings().autoLoadHostSave.load()) {
        GameState::Get().SetStatus(why + " " + file + " is here: load it from Load Game.");
        return;
    }
    m_loadCheck.active = false;   // v0.19.9 (ME3 v0.18.20 Q2): a newer load replaces the one being checked
    // v0.11.0 (two-PC crash 19:55: a load inside the running world): always load from the main menu.
    if (!SameNoCase(EngineBridge::Get().MapName(), "EntryMenu")) {
        m_menuLoad = MenuLoad{ true, career, file, why, EngineBridge::NowMs(), 0, 0, tries };
        Log("PortSave: going to the main menu first, then loading " + career + "/" + file + " there");
        LeaveForMenu(why, true);
        return;
    }
#if ME_GAME == 1
    // v0.21.429 (E451-1, me1-qa RUNT2 000451: the save had come during the map change, so the load ran in the main menu's first tick; the engine's
    // save scan in it (SFXEngine.ScanSaveData) keeps the audio device updating while it waits, and by the native code a sound component of the
    // level just left most likely still named a freed sound cue: +0x300E9D): a menu younger than 2 s waits, as after LeaveForMenu above; MenuLoadTick then loads
    if (const double nowMs = EngineBridge::NowMs(); m_menuUpEpoch != EngineBridge::Get().WorldEpoch() || nowMs - m_menuUpMs < 2000.0) {
        m_menuLoad = MenuLoad{ true, career, file, why, nowMs, 0, 0, tries };
        Log("PortSave: the main menu has just come up; loading " + career + "/" + file + " 2 s into it");
        return;
    }
#endif
    m_menuLoad.pending = false;
    Log("PortSave: loading the host's save " + career + "/" + file + " (" + why + ")");
    ExpectWorldChange("loading the host's save: " + why);
    if (EngineBridge::Get().LoadSaveFile(LocalCareer(career), file)) {
        GameState::Get().SetStatus(why + " Loading " + file + "...");
        m_loadingFile = file;
        m_loadCheck = LoadCheck{ true, career, file, why, EngineBridge::Get().WorldEpoch(), EngineBridge::NowMs(), tries };
    } else {
        GameState::Get().SetStatus(why + " Could not load " + file + " automatically: use Load Game.");
    }
}

void PortSave::LeaveForMenu(const std::string& why, bool force) {
    if (SameNoCase(EngineBridge::Get().MapName(), "EntryMenu")) return;
    if (!m_leave.pending) Log("PortSave: leaving for the main menu once the world is idle (" + why + ")");
    m_leave.pending = true;
    m_leave.why = why;
    m_leave.force = m_leave.force || force;
    m_leave.sinceMs = m_leave.sinceMs > 0 ? m_leave.sinceMs : EngineBridge::NowMs();
    GameState::Get().SetStatus(why + " Returning to the main menu...");
}

void PortSave::LeaveTick(double now) {
    if (!m_leave.pending) return;
    EngineBridge& eb = EngineBridge::Get();
    if (SameNoCase(eb.MapName(), "EntryMenu")) { m_leave = LeaveMenu{}; return; }
    std::string wait;
    if (!eb.WorldSettled()) wait = "the world is still loading";
    else if (eb.MsSinceLastPossess() < 1000.0) wait = "a possession change just happened";
    else {
        const std::string lvl = eb.StreamingPendingLevel();
        if (!lvl.empty()) wait = "level " + lvl + " is streaming";
    }
    const bool timedOut = now - m_leave.sinceMs > 10000.0;
    if (!wait.empty() && !timedOut) {
        if (wait != m_leave.waitingFor) { m_leave.waitingFor = wait; Log("PortSave: main menu waits: " + wait); }
        return;
    }
    if (!wait.empty()) Log("PortSave: going to the main menu after 10 s although " + wait);
    const LeaveMenu l = m_leave;
    m_leave = LeaveMenu{};
    eb.ReturnToMainMenu(l.why, l.force);
}

// v0.11.0: a load that waited for the main menu runs 2 s after the menu is up (60 s at most).
void PortSave::MenuLoadTick(double now) {
    if (!m_menuLoad.pending) return;
    if (now - m_menuLoad.sinceMs > 60000.0) {
        m_menuLoad.pending = false;
        Log("PortSave: the main menu never came up for loading " + m_menuLoad.file + "; load it from Load Game");
        GameState::Get().SetStatus(m_menuLoad.why + " Load " + m_menuLoad.file + " from Load Game.");
        return;
    }
    EngineBridge& eb = EngineBridge::Get();
    if (!SameNoCase(eb.MapName(), "EntryMenu")) { m_menuLoad.menuSinceMs = 0; return; }
    // v0.19.9 (ME3 v0.18.20 Q2): another main menu world (ME3 000330: a second one 2.6 s after the first) starts the 2 s again
    if (m_menuLoad.menuSinceMs > 0 && m_menuLoad.menuEpoch != eb.WorldEpoch()) {
        Log("PortSave: another main menu world came up; loading " + m_menuLoad.file + " 2 s into it");
        m_menuLoad.menuSinceMs = 0;
    }
    if (m_menuLoad.menuSinceMs <= 0) { m_menuLoad.menuSinceMs = now; m_menuLoad.menuEpoch = eb.WorldEpoch(); }
    if (now - m_menuLoad.menuSinceMs < 2000.0) return;
    const MenuLoad l = m_menuLoad;
    m_menuLoad.pending = false;
    LoadNow(l.career, l.file, l.why, l.tries);
}

// v0.19.9 (ME3 v0.18.20 Q2): did the load from the main menu start a world? A new main menu world after it, or the same
// menu world 30 s later, means the game dropped it; it goes again on the menu now up, 2 s into it.
void PortSave::LoadCheckTick(double now) {
    if (!m_loadCheck.active || m_menuLoad.pending) return;
    EngineBridge& eb = EngineBridge::Get();
    const std::string map = eb.MapName();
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
        Log("PortSave: the game dropped the load of " + c.career + "/" + c.file + " (" + dropped + ") 3 times; load it from Load Game");
        GameState::Get().SetStatus(c.why + " " + c.file + " didn't load: load it from Load Game.");
        return;
    }
    Log("PortSave: the game dropped the load of " + c.career + "/" + c.file + " (" + dropped + "); loading it again (try " +
        std::to_string(c.tries + 2) + " of 3)");
    // v0.20.51 (the 5 Nov people session, L3: a downloaded John02_08 stayed on the main menu twice; after a rejoin the host's
    // fresh save loaded at once): ask the host again; asked twice for the same file, the host writes a fresh save for us
    if (c.tries == 0) { Log("PortSave: asking the host for a fresh save as well"); RequestHostSave(true); }
    m_menuLoad = MenuLoad{ true, c.career, c.file, c.why, now, 0, 0, c.tries + 1 };
}

// Host side of the same feature: make a fresh save the client can load. Retried until the game
// allows saving (not in combat or a cutscene) or any save gets written (autosave included).
void PortSave::HostRequestSave(const std::string& why) {
    if (!NetManager::Get().IsHost()) return;
    if (!m_saveWanted) Log("PortSave: will save for clients (" + why + ")");
    m_saveWanted = true;
    m_saveWhy = why;
    m_saveWantedSinceMs = EngineBridge::NowMs();
    m_saveWantedWrite = m_lastWriteTime;
    m_saveReasonLogged = "\x01";   // v0.21.142 (me2-qa 003261): not a reason, so the first refusal is logged even without one
    m_followWaitTold = false;
    m_menuWaitTold = nullptr;   // v0.15.0
    m_quickSaveMs = 0;
    m_joinHoldChecked = false;  // v0.19.9 (D2): the first check of a new request is logged either way
    m_joinHoldNearLogged = false;
    m_joinTookLast = false;
}

void PortSave::HostSaveRequestTick(double now) {
    if (!m_saveWanted) { m_joinHold = false; return; }
    if (m_lastWriteTime != m_saveWantedWrite) {           // a save went out (ours, an autosave...)
        m_saveWanted = false;
        m_joinHold = false;
        m_quickSaveMs = 0;
        Log("PortSave: saved for clients (" + m_saveWhy + ")");
        return;
    }
    // v0.19.8 (WORKLIST_2026-10-26c E2): a QuickSave that wrote no career save in 15 s isn't retried every 10 s for
    // 10 minutes: clients get the save we play from (a joiner fetches it after its own 15 s). ME1's QuickSave returns
    // without a word while a message box is up; ME2's while its own checks refuse.
    if (m_quickSaveMs > 0 && now - m_quickSaveMs > 15000.0) {
        EngineBridge& eb = EngineBridge::Get();
        std::string reason;
        const bool can = eb.CanSave(&reason);
        const HostSaveInfo from = GetHostSaveInfo();
        Log("PortSave: our QuickSave wrote no career save in 15 s (engine save now '" + eb.CurrentSaveFilename() + "'; CanSave " +
            (can ? std::string("yes") : "no: " + (reason.empty() ? std::string("(no reason given)") : reason)) +
            (GameInfo::kGameId == 1 ? "; ME1's QuickSave says nothing while a message box is up" : "") + "); clients get " +
            (from.valid ? from.career + "/" + from.file : std::string("no save (none found)")) + " (" + m_saveWhy + ")");
        m_saveWanted = false;
        m_quickSaveMs = 0;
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
                Log(std::string("PortSave: the host ") + where + "; clients keep waiting for its save (" + m_saveWhy + ")");
                if (NetManager::Get().ConnectedClientCount() > 0)
                    PortHud::Get().SendChat(std::string("[co-op] The host ") + where + ". Keep waiting: your game loads the host's save once the host is in the game.");
            }
            return;
        }
    }
    // v0.21.142 (me2-qa 003261, Arrival's BioP_ArvLvl3 by `open`, Shepard captive: the game refused every save for 10 min, the request
    // was dropped and the client stayed on the old map with no word): a map follow keeps trying after the 10 minutes; the clients are told
    // once. It ends with a save, a new request (the next map) or no client left. Joins keep their 10 minutes (user decision 26 Oct).
    if (m_saveWhy.rfind("the host reached ", 0) == 0 && NetManager::Get().ConnectedClientCount() == 0) {
        m_saveWanted = false;
        Log("PortSave: no client left; stopped saving for clients (" + m_saveWhy + ")");
        return;
    }
#if ME_GAME == 2
    // v0.21.314 (E257-1, 000257): after the 10 minutes a joiner loaded the attack's own save and was Joker itself, in a world of its own. While
    // the host plays Joker the 10 minutes don't count; they begin when that section is over
    const bool jokerHere = PortSquad::Get().HostPlaysJoker();
    if (jokerHere) m_saveWantedSinceMs = now;
#else
    const bool jokerHere = false;
#endif
    if (now - m_saveWantedSinceMs > 600000.0 && m_saveWhy.rfind("the host reached ", 0) == 0) {
        if (!m_followWaitTold) {
            m_followWaitTold = true;
            Log("PortSave: the game hasn't let us save for 10 min; clients keep waiting (" + m_saveWhy + ")");
            PortHud::Get().SendChat("[co-op] The host's game can't save here yet, so your game stays where it is. It follows as soon as the host can save.");
        }
    } else if (now - m_saveWantedSinceMs > 600000.0) {
        m_saveWanted = false;
        if (m_joinHold) Log("PortSave: the joining player stops waiting; it loads our last save");
        m_joinHold = false;
        Log("PortSave: gave up saving for clients after 10 min in the game (" + m_saveWhy + ")");
        return;
    }
    if (now - m_lastSaveAttemptMs < 3000.0) return;
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.InGame() || !eb.WorldSettled()) return;
    m_lastSaveAttemptMs = now;
    std::string reason;
    bool can = eb.CanSave(&reason);
    // v0.21.317 (me1-qa 003762: a player joined on the host's failure screen; the QuickSave of the dead game replaced the career's own
    // and brought the player into it): no save until the host has loaded one; the joiner waits (HostMenuStateTick). ME2: v0.21.201
    if (can && PortGame::GameOver()) { can = false; reason = "the mission failed; the host loads a save first"; }
    // v0.21.315 (E261-1, 000261: our QuickSave 2 s into the world after the attack still had the attack's levels in it; the joiner loaded it, stood in
    // the debriefing with them, and JokerTick sent it through the main menu to our next save): not before those levels are gone here
    if (can && jokerHere) { can = false; reason = "the attack on the Normandy isn't over here yet"; }
    if (can && m_probeCantSave) { can = false; reason = "the probe says no (cooptest cantsave)"; }
    if (!can) {
        if (reason != m_saveReasonLogged) {
            m_saveReasonLogged = reason;
            Log("PortSave: can't save for clients yet: " + (reason.empty() ? std::string("(no reason given)") : reason));
        }
        // v0.21.145 (me2-qa 003297, BioP_N7DriveBy by open: the game wrote its ChapterSave there at 03:34:29, 5 s before this world
        // settled and the map went out, so the client, not waiting yet, took it as a plain save; then the game refused every save
        // for the whole drive): a map follow the game refuses is answered with our save made in this same world and map, sent
        // again now that the clients wait for it (2 s after the map went out, so it arrives after the map)
        if (m_saveWhy.rfind("the host reached ", 0) == 0 && m_savedInfo.valid && m_savedEpoch == eb.WorldEpoch() &&
            SameNoCase(m_savedMap, eb.MapName()) && now - m_saveWantedSinceMs > 2000.0 &&
            AnnounceSave(m_savedInfo, SaveChangeKind::Saved)) {
            m_saveWanted = false;
            Log("PortSave: saved for clients (" + m_saveWhy + "): the game won't save now, so our save made here at this world's start (" +
                m_savedInfo.career + "/" + m_savedInfo.file + ") was sent again");
            return;
        }
        // v0.19.9 (WORKLIST_2026-10-26d D2, ME3 v0.18.17 M5.1): a joining player waits for this save rather than load a last
        // save made in another part of the map. ME3 v0.18.20 Q1: once a joiner waits, it waits for this save (until a save
        // goes out or the 10 minutes are up), whatever later checks say.
        if (m_saveWhy.size() > 7 && m_saveWhy.compare(m_saveWhy.size() - 7, 7, " joined") == 0) {
            std::string where;
            bool elsewhere = LastSaveElsewhere(GetHostSaveInfo(), where);
            if (jokerHere && !elsewhere) { elsewhere = true; where = "would make the joiner Joker too (the attack on the Normandy)"; }   // v0.21.314
            // v0.21.192 (me2-qa 003641, PtyMtL: the joiner had loaded our AutoSave by its 15 s fallback at 17:34:26; at 17:35:58 a goto
            // took Shepard 3419 units away and the hold came on, telling a client already playing that it waited, for 8 more minutes):
            // once the joiner took our last save, a later move does not start the hold (our next save still brings it to us)
            const bool hold = (elsewhere && !m_joinTookLast) || m_joinHold;
            if (hold != m_joinHold || !m_joinHoldChecked)
                Log(std::string("PortSave: ") + (hold ? "the joining player waits for our save: our last save " + where
                                                     : "our last save " + where + "; the joining player may load it"));
            else if (hold && !elsewhere && !m_joinHoldNearLogged) {
                m_joinHoldNearLogged = true;
                Log("PortSave: our last save " + where + "; the joining player already waits, so it keeps waiting for our save");
            }
            m_joinHold = hold;
            m_joinHoldChecked = true;
        }
        return;
    }
    if (eb.QuickSave() && m_quickSaveMs == 0) m_quickSaveMs = now;
    m_saveWantedWrite = m_lastWriteTime;                  // wait for the disk watch to see the write
    m_lastSaveAttemptMs = now + 7000.0;                   // ~3 s until it is announced: don't save twice
}

// ===========================================================================
// Client: no own saves, no own loads (v0.6.0, roadmap stage 1 item 2)
// ===========================================================================
// v0.19.0: the ports keep the game's own "can't save" reason (its TLK ids differ per game); only the flag is ours.
void PortSave::ClientNoSaveTick() {
    EngineBridge& eb = EngineBridge::Get();
    if (!PortGame::ClientSaveBlock(true)) return;          // ME2: BioPlayerController.bKismetNoSave; ME1: a no-save volume count
    m_noSaveOn = true;
    if (!m_noSaveLogged && eb.WorldSettled()) {
        m_noSaveLogged = true;
        std::string why;
        const bool can = eb.CanSave(&why);
        Log(std::string("PortSave: saving is off while connected to a host (CanSave -> ") + (can ? "yes?!" : "no") +
            ", reason '" + why + "')");
    }
}

void PortSave::RestoreNoSave() {
    if (!m_noSaveOn) return;
    m_noSaveOn = false;
    m_noSaveLogged = false;
    if (PortGame::ClientSaveBlock(false)) Log("PortSave: saving allowed again (left the session)");
}

void PortSave::ExpectWorldChange(const std::string& why) {
    m_expectUntilMs = EngineBridge::NowMs() + 120000.0;
    m_expectWhy = why;
}

// QuickLoad and the Load menu go through SFXEngine.QueueSaveGameCommand from script (not
// interceptable). Instead, once each new world settles, compare it with the last one: a different
// save file (or the same map reloaded, or a load from the main menu) that the mod didn't start is the
// player's own load, and the client goes back to the host's save. Same save on another map = travel.
void PortSave::ClientWorldWatch(double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (eb.WorldEpoch() != m_watchEpoch) { m_watchEpoch = eb.WorldEpoch(); m_watchSettledThisEpoch = false; }
    if (m_watchSettledThisEpoch || !eb.WorldSettled()) return;
    m_watchSettledThisEpoch = true;
    const std::string map = eb.MapName();
    const std::string save = eb.CurrentSaveFilename();
    if (SameNoCase(map, "EntryMenu")) { m_watchMap = map; return; }
    const bool expected = now < m_expectUntilMs;
    if (!m_watchBaselined || expected) {
        if (expected) Log("PortSave: world change expected (" + m_expectWhy + "): " + map);
        // H2.4 (WORKLIST_2026-10-22b): the status line said "Loading <file>..." after the load had settled
        if (expected && m_expectWhy.rfind("loading the host's save", 0) == 0 && m_client.known)
            GameState::Get().SetStatus("Playing the host's save (" + (m_loadingFile.empty() ? m_client.file : m_loadingFile) + ").");   // v0.19.9 (ME3 Q2.3)
        if (expected && m_expectWhy.rfind("loading the host's save", 0) == 0) {   // v0.21.208: JoinWaitTick
            m_inPlayMs = now;
            m_inPlayEpoch = eb.WorldEpoch();
        }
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
        Log("PortSave: the client loaded a save the mod didn't start ('" + save + "' on " + map +
            (newSave ? ", different save" : fromMenu ? ", from the main menu" : ", same map reloaded") + "); resyncing with the host");
        GameState::Get().SetStatus("You loaded your own save; resyncing with the host...");
        RequestHostSave(true);
    } else {
        Log("PortSave: world changed to " + map + " (travel, same save)");
    }
    m_watchMap = map;
    m_watchSave = save;
}

void PortSave::ClientTick() {
    if (!m_client.known) return;
    std::wstring career, file;
    const std::string mine = EngineBridge::Get().CurrentSaveFilename();
    m_client.loadedHere = !mine.empty() && SplitEngineSaveName(mine, career, file) &&
                          SameNoCase(Narrow(career), LocalCareer(m_client.career)) && SameNoCase(Narrow(file), m_client.file);
}

HostSaveInfo PortSave::GetHostSaveInfo() {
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

HostSaveInfo PortSave::EngineSaveInfo() {
    HostSaveInfo info;
    const std::wstring root = SaveRoot();
    if (root.empty()) return info;

    // 1. The save the engine says is current. Filename may be a bare name or a path.
    std::string engineName = EngineBridge::Get().CurrentSaveFilename();
    std::wstring career, file;
    auto fill = [&](const std::wstring& c, const std::wstring& full) {
        uint32_t size = 0; FILETIME mt{};
        if (!IsCareerSave(c, full.substr(full.find_last_of(L'\\') + 1)) || !StatFile(full, size, mt)) return false;
        info.valid = true;
        info.career = Narrow(c);
        info.file = Narrow(full.substr(full.find_last_of(L'\\') + 1));
        info.fullPath = full;
        info.sizeBytes = size;
        info.ageSeconds = AgeSeconds(mt);
        info.writeTime = (static_cast<uint64_t>(mt.dwHighDateTime) << 32) | mt.dwLowDateTime;
        return true;
    };
    if (!engineName.empty() && SplitEngineSaveName(engineName, career, file)) {
        if (fill(career, root + L"\\" + career + L"\\" + file)) {
            info.fromEngine = true;
            m_playingFrom = info;
            return info;
        }
    } else if (!engineName.empty() && engineName.find_first_of("\\/") == std::string::npos) {
        // v0.19.8 (E2): a bare name (no folder): the career folder that has it.
        std::wstring stem = Widen(engineName);
        if (stem.find(L'.') == std::wstring::npos) stem += L".pcsav";
        WIN32_FIND_DATAW fc;
        HANDLE hc = FindFirstFileW((root + L"\\*").c_str(), &fc);
        if (hc != INVALID_HANDLE_VALUE) {
            do {
                if (!(fc.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fc.cFileName[0] == L'.') continue;
                if (GetCoopSlot() > 1 && _wcsnicmp(fc.cFileName, L"Coop_", 5) == 0) continue;
                if (fill(fc.cFileName, root + L"\\" + fc.cFileName + L"\\" + stem)) break;
            } while (FindNextFileW(hc, &fc));
            FindClose(hc);
        }
        if (info.valid) {
            info.fromEngine = true;
            m_playingFrom = info;
            if (engineName != m_engineNameLogged) {
                m_engineNameLogged = engineName;
                Log("PortSave: the engine's save '" + engineName + "' has no folder; found it as " + info.career + "/" + info.file);
            }
            return info;
        }
    }
    if (!engineName.empty() && engineName != m_engineNameLogged) {
        m_engineNameLogged = engineName;
        Log("PortSave: the engine's current save '" + engineName + "' isn't on disk as a career save" +
            (m_playingFrom.valid ? "; the save we play from is " + m_playingFrom.career + "/" + m_playingFrom.file : std::string()));
    }

    // 2. v0.19.8 (E2): the last engine save that was on disk: the save the host plays from.
    if (m_playingFrom.valid) {
        const std::wstring c = Widen(m_playingFrom.career), full = m_playingFrom.fullPath;
        info = HostSaveInfo{};
        if (fill(c, full)) { info.lastKnown = true; return info; }
    }

    // 3. Fallback: newest .pcsav across careers (what v0.3.x always did).
    return NewestSaveOnDisk();
}

namespace PortGame {   // v0.21.82 (ME2): see PortGame.hpp
static ReloadedSaveFn s_reloadedSave = nullptr;
static bool s_holdIfReloadUnknown = false;
void RegisterReloadedSave(ReloadedSaveFn fn, bool holdIfUnknown) { s_reloadedSave = fn; s_holdIfReloadUnknown = holdIfUnknown; }
bool HoldIfReloadUnknown() { return s_holdIfReloadUnknown; }
bool HasReloadedSave() { return s_reloadedSave != nullptr; }
bool ReloadedSave(std::string& career, std::string& file) { return s_reloadedSave && s_reloadedSave(career, file); }
} // namespace PortGame

HostSaveInfo PortSave::ReloadedSave() {
    HostSaveInfo newest = NewestSaveOnDisk();
    if (!PortGame::HasReloadedSave()) {
        Log("PortSave: this game doesn't name the save it went back to: the newest on disk is taken");
        return newest;
    }
    std::string career, file;
    const bool named = PortGame::ReloadedSave(career, file);
    HostSaveInfo info;
    const std::wstring root = SaveRoot();
    const std::wstring c = Widen(career), f = Widen(file);
    uint32_t size = 0; FILETIME mt{};
    if (named && !root.empty() && IsSafePathComponent(career) && IsSafeSaveFileName(file) && IsCareerSave(c, f) && StatFile(root + L"\\" + c + L"\\" + f, size, mt)) {
        info.valid = true;
        info.career = career;
        info.file = file;
        info.fullPath = root + L"\\" + c + L"\\" + f;
        info.sizeBytes = size;
        info.ageSeconds = AgeSeconds(mt);
        info.writeTime = (static_cast<uint64_t>(mt.dwHighDateTime) << 32) | mt.dwLowDateTime;
    }
    COOP_EXPECT_MSG(info.valid, "R2432.reloadedsave", "the save the game reloaded isn't known (" + (named ? career + "/" + file + " isn't on disk" : std::string("the game names none")) +
                                                     "): " + (PortGame::HoldIfReloadUnknown() ? "nothing" : "the newest on disk") + " is announced");
    if (!info.valid && PortGame::HoldIfReloadUnknown()) {   // v0.21.203 (ME1): not asked again for this reload
        GameState::Get().SetStatus("The mod can't tell which save your game went back to, so the other players stay behind. Load a save: they follow that.");
        return info;
    }
    if (!info.valid) return newest;
    if (newest.valid && newest.fullPath != info.fullPath)
        Log("PortSave: the host's game went back to " + career + "/" + file + ", not to the newest save on disk (" + newest.career + "/" + newest.file + ")");
    return info;
}

HostSaveInfo PortSave::NewestSaveOnDisk() {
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
        if (!IsCareerSave(fc.cFileName, L"")) continue;   // v0.19.8 (E2): ME1's PROFILE folder
        std::wstring careerDir = root + L"\\" + fc.cFileName;
        WIN32_FIND_DATAW fs;
        HANDLE hs = FindFirstFileW((careerDir + L"\\*.pcsav").c_str(), &fs);
        if (hs == INVALID_HANDLE_VALUE) continue;
        do {
            if (fs.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            if (!IsCareerSave(fc.cFileName, fs.cFileName)) continue;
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

// ===========================================================================
// v0.19.9 (WORKLIST_2026-10-26d D2): the join hold, ME3's SaveSync as of v0.18.20
// ===========================================================================
// Where the host's world was when `info` was saved or loaded.
void PortSave::RecordSpot(const HostSaveInfo& info, const char* why) {
    if (!info.valid) return;
    EngineBridge& eb = EngineBridge::Get();
    m_spot.valid = true;
    m_spot.path = info.fullPath;
    m_spot.writeTime = info.writeTime;
    m_spot.map = eb.MapName();
    m_spot.why = why;
    m_spot.levels = PortWorld::Get().VisibleLevelList();
    APawn* me = eb.PlayerPawn();
    m_spot.haveAt = me != nullptr;
    if (me) { const FVector at = eb.Location(me); m_spot.atX = at.X; m_spot.atY = at.Y; m_spot.atZ = at.Z; }
}

// A new world that came from a load (another save, or the same map again) is where the engine's save was made; a travel
// (same save, another map) isn't, and keeps the spot it had. 3 s after the world settles, when its first levels are shown.
// Every 5 s after that, the levels shown in every sample of this world so far (m_alwaysVisible) are kept.
void PortSave::SpotWorldTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
#if ME_GAME == 1
    if (eb.WorldEpoch() != m_spotEpoch && IsCreatedLookName(eb.CurrentSaveFilename())) m_spot.valid = false;   // v0.21.420: a spot of the career before
#endif
    if (eb.WorldEpoch() != m_spotEpoch) { m_spotEpoch = eb.WorldEpoch(); m_spotSettledMs = 0; m_spotDone = false; m_alwaysVisible.clear(); m_alwaysSampled = false; }
    if (!eb.InGame() || !eb.WorldSettled()) return;
    const std::string map = eb.MapName();
    if (map.empty() || map == "None" || SameNoCase(map, "EntryMenu") || SameNoCase(map, "BioP_Char")) return;
    if (m_spotSettledMs > 0 && now - m_spotSettledMs >= 3000.0 && now - m_alwaysSampleMs >= 5000.0) {
        m_alwaysSampleMs = now;
        const std::vector<std::string> vis = PortWorld::Get().VisibleLevelList();
        if (!m_alwaysSampled) { m_alwaysVisible = vis; m_alwaysSampled = true; }
        else {
            std::vector<std::string> keep;
            for (const std::string& a : m_alwaysVisible)
                for (const std::string& v : vis) if (SameNoCase(a, v)) { keep.push_back(a); break; }
            m_alwaysVisible.swap(keep);
        }
    }
#if ME_GAME == 1
    // v0.21.294 (me1-qa 003580: the host saved beside Chakwas, then hosted; the join said "our last save John04_32.pcsav wasn't saved
    // or loaded in this game here", and the joiner waited the whole 10 minutes): before hosting, the disk is watched as the host's
    // HostTick does once a session runs (every 3 s here); a save written in this world, its write time held for one poll, is where
    // it was made. The first poll of a world is the baseline (a save from before this world is no save made here).
    if (!NetManager::Get().IsActive() && m_spotSettledMs > 0 && now - m_spotSettledMs >= 3000.0 && now - m_soloPollMs >= 3000.0) {
        m_soloPollMs = now;
        if (m_soloWatchEpoch != eb.WorldEpoch()) { m_soloWatchEpoch = eb.WorldEpoch(); m_soloBaselined = false; }
        const HostSaveInfo newest = NewestSaveOnDisk();
        if (!m_soloBaselined) { m_soloBaselined = true; m_soloWrite = newest.valid ? newest.writeTime : 0; m_soloSettling = 0; }
        else if (newest.valid && newest.writeTime > m_soloWrite) {
            if (newest.writeTime != m_soloSettling) m_soloSettling = newest.writeTime;
            else {
                m_soloWrite = newest.writeTime;
                RecordSpot(newest, "saved");
                Log("PortSave: we saved " + newest.career + "/" + newest.file + " on " + map + " before hosting: a joiner may load it here");
            }
        }
    }
#endif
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
    if (info.valid && (info.fromEngine || info.lastKnown)) RecordSpot(info, "loaded");
}

// ME3 v0.18.19 P1 / v0.18.20 Q1: within kSpotNearUnits of the save spot a joiner may load the save whatever the levels say;
// with no changing level shown, over kSpotFarUnits is elsewhere.
static constexpr float kSpotNearUnits = 1000.0f;
static constexpr float kSpotFarUnits = 5000.0f;

bool PortSave::LastSaveElsewhere(const HostSaveInfo& info, std::string& why) {
    if (!info.valid) { why = "(none) can't be sent anyway"; return false; }
    if (!m_spot.valid || m_spot.path != info.fullPath || m_spot.writeTime != info.writeTime) {
        why = info.file + " wasn't saved or loaded in this game here, so where it was made isn't known";
        return true;
    }
    EngineBridge& eb = EngineBridge::Get();
    const std::string map = eb.MapName();
    if (!SameNoCase(map, m_spot.map)) { why = info.file + " was made on " + m_spot.map + " (we are on " + map + ")"; return true; }
    // ME3 v0.18.18 N1: only the levels that came and went in this world count (the ones shown in every sample are left out);
    // with none of those shown now, Shepard's distance from where the save was made decides.
    auto always = [&](const std::string& n) {
        for (const std::string& a : m_alwaysVisible) if (SameNoCase(a, n)) return true;
        return false;
    };
    std::vector<std::string> now;
    for (const std::string& n : PortWorld::Get().VisibleLevelList()) if (!always(n)) now.push_back(n);
    int shared = 0, spotCount = 0;
    for (const std::string& o : m_spot.levels) if (!always(o)) ++spotCount;
    for (const std::string& n : now)
        for (const std::string& o : m_spot.levels) if (SameNoCase(n, o)) { ++shared; break; }
    float dist = -1.0f;
    if (m_spot.haveAt && eb.PlayerPawn()) dist = (eb.Location(eb.PlayerPawn()) - FVector(m_spot.atX, m_spot.atY, m_spot.atZ)).Size();
    char tail[220];
    snprintf(tail, sizeof(tail), " showed %d of the %d changing levels shown now (%d of its own; %d always shown left out); Shepard is %.0f units from where it was made",
             shared, static_cast<int>(now.size()), spotCount, static_cast<int>(m_alwaysVisible.size()), dist);
    why = info.file + " (" + m_spot.why + " here)" + tail;
    if (dist >= 0.0f && dist <= kSpotNearUnits) { why += " (near enough: the levels don't count)"; return false; }
    if (!now.empty()) return shared * 2 < static_cast<int>(now.size());
    return dist > kSpotFarUnits;
}

void PortSave::HostMenuStateTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    const std::string map = eb.MapName();
    const bool failed = m_saveWanted && PortGame::GameOver();   // v0.21.317 (ME2 v0.21.201): a joiner doesn't fall back to our last save meanwhile
    const uint8_t where = SameNoCase(map, "EntryMenu") ? HostMenuWhere::MainMenu : SameNoCase(map, "BioP_Char") ? HostMenuWhere::CharacterCreation
                        : m_joinHold || failed ? HostMenuWhere::CantSaveHere : HostMenuWhere::InGame;
    if (where == m_sentWhere && (where == HostMenuWhere::InGame || now - m_whereSentMs < 5000.0)) return;
    if (NetManager::Get().ConnectedClientCount() == 0) { m_sentWhere = 0xFF; return; }
    if (where != m_sentWhere) Log(std::string("PortSave: told the clients the host is ") + (where == HostMenuWhere::MainMenu ? "at the main menu" :
                                  where == HostMenuWhere::CharacterCreation ? "creating a character" :
                                  where == HostMenuWhere::CantSaveHere ? "in a game where it can't save for them yet (a joiner waits)" : "in a game"));
    m_sentWhere = where;
    m_whereSentMs = now;
    HostMenuStatePacket p{};
    p.where = where;
    NetManager::Get().Broadcast(CH_LOBBY, p, true);
}

void PortSave::OnPlayerJoined(uint8_t slot) {
    m_sentWhere = 0xFF;                                   // the next tick sends it to everyone, the new player included
    // v0.21.21 (me1-qa 001431, the user's second ME1 fix queue item 5: on every rejoin the host logged "Player 2's game didn't load
    // John04_QuickSave" 24 ms after its join save and saved again 10 s later, though the client had loaded the first): what we
    // sent this slot before belongs to its last connection; its first ask in this one is no "didn't load"
    if (slot < kMaxPlayers) { m_sentKey[slot].clear(); m_sentMs[slot] = 0; }
}

// v0.19.10 (Cowork's v0.19.9 run 000357: "save request open (Player 2 joined)" after that player had left): a save asked
// for a joining player who left before it was made is dropped; its rejoin asks again.
void PortSave::OnPlayerLeft(uint8_t slot) {
    if (slot < kMaxPlayers) { m_sentKey[slot].clear(); m_sentMs[slot] = 0; }   // v0.21.21: see OnPlayerJoined
    if (!NetManager::Get().IsHost() || !m_saveWanted || m_saveWhy != "Player " + std::to_string(slot + 1) + " joined") return;
    m_saveWanted = false;
    m_quickSaveMs = 0;
    if (m_joinHold) m_sentWhere = 0xFF;                   // the clients hear the hold is off
    m_joinHold = false;
    Log("PortSave: Player " + std::to_string(slot + 1) + " left before our save for it; the save request is dropped");
}

void PortSave::ProbeCantSave(bool on) {
    m_probeCantSave = on;
    Log(std::string("PortSave: probe cantsave ") + (on ? "on: saves for clients are refused as if the game said no" : "off: the game's own answer again"));
}

void PortSave::ProbeSpot() {
    const HostSaveInfo info = GetHostSaveInfo();
    std::string where;
    const bool elsewhere = LastSaveElsewhere(info, where);
    Log("PortSave: spot: our last save " + where + (elsewhere ? "; a joiner would wait for our next save" : "; a joiner may load it") +
        "; save request " + (m_saveWanted ? "open (" + m_saveWhy + ")" : std::string("none")) + ", join hold " + (m_joinHold ? "on" : "off") +
        (m_probeCantSave ? ", probe cantsave on" : ""));
}

void PortSave::HandleSaveRequest(uint8_t slot) {
#if ME_GAME == 1
    if (m_opening.step == OpeningStep::Saving) {   // v0.21.405
        Log("PortSave: Player " + std::to_string(slot + 1) + " asked for our save while the opening's is being written: it is announced in a moment");
        return;
    }
#endif
    HostSaveInfo info = GetHostSaveInfo();
    if (!info.valid) {
        Log("PortSave: no save file found to send");
        return;
    }
#if ME_GAME == 1
    // v0.21.422 (E400-1): at the main menu or during a load the newest file on disk is only a guess, and the player would sit in it alone
    if (!info.fromEngine && !info.lastKnown && (SameNoCase(EngineBridge::Get().MapName(), "EntryMenu") || !EngineBridge::Get().WorldSettled())) {
        Log("PortSave: Player " + std::to_string(slot + 1) + " asked for our save, but we are at the main menu or loading, in no save yet: not sent; the save we load or make next brings that player in");
        return;
    }
#endif
    // v0.21.287 (ME1 people session 19 Dec, #1: the host had started a new career's intro; the joiners' 15 s fallback got the newest
    // file on disk, another career's save from 4 days before on Therum, and sat in a Mako there until the host's first autosave):
    // in a world of the host's own, a file that is neither the engine's save nor the last one we played from, and over an hour
    // old, isn't where the host is. Nothing is sent; the host's next save (announced to every client) brings them in.
    // v0.21.305 (me1-qa 003620: a new career's host sent another career's AutoSave, 755 s old, when the waiting client asked for one): the
    // game knows where each save it made or loaded was made (m_spot, the joiner's wait uses it), so any age is refused (ME2 too since v0.21.330).
    // A host that changes careers loads or writes a save of the new one: that is the engine's or the disk watch's, never this fallback
    const bool notOurs = !m_spot.valid || m_spot.path != info.fullPath || m_spot.writeTime != info.writeTime;
    if (!info.fromEngine && !info.lastKnown && notOurs && EngineBridge::Get().WorldSettled() &&
        !SameNoCase(EngineBridge::Get().MapName(), "EntryMenu")) {
        Log("PortSave: Player " + std::to_string(slot + 1) + " asked for our save, but our game has none of its own yet (a new career?); "
            "the newest on disk, " + info.career + "/" + info.file + ", is " + std::to_string(info.ageSeconds / 60) +
            " min old and isn't where we are: not sent; our next save brings that player in");
        return;
    }
    // v0.20.51: the same player asking again for the file it was sent (its game didn't load it) gets a fresh save too
    if (slot < kMaxPlayers) {
        const double now = EngineBridge::NowMs();
        // v0.21.66 (ME1 QA 001610/001612: a fresh save was made after every follow load, while the client still loaded the one just
        // sent): the QuickSave keeps its name, so the same name with a new write time is a new file, not a repeat request
        const std::string name = info.career + "/" + info.file;
        const std::string key = name + "|" + std::to_string(static_cast<unsigned long long>(info.writeTime));
        if (m_sentKey[slot] == key && now - m_sentMs[slot] < 600000.0) HostRequestSave("Player " + std::to_string(slot + 1) + "'s game didn't load " + name);
        m_sentKey[slot] = key;
        m_sentMs[slot] = now;
        if (m_saveWanted && !m_joinHold && m_saveWhy == "Player " + std::to_string(slot + 1) + " joined") m_joinTookLast = true;   // v0.21.192
    }
    if (info.sizeBytes == 0 || info.sizeBytes > kMaxSaveFileBytes) {
        Log("PortSave: refusing to send " + info.file + " (size " + std::to_string(info.sizeBytes) + ")");
        return;
    }
    std::ifstream f(info.fullPath.c_str(), std::ios::binary);
    std::vector<uint8_t> buf(sizeof(SaveStateHeaderPacket) + info.sizeBytes);
    if (!f.read(reinterpret_cast<char*>(buf.data() + sizeof(SaveStateHeaderPacket)), info.sizeBytes)) {
        Log("PortSave: failed to read " + Narrow(info.fullPath));
        return;
    }
    SaveStateHeaderPacket hdr{};
    hdr.totalSizeBytes = info.sizeBytes;
    hdr.crc32 = Crc32(buf.data() + sizeof(SaveStateHeaderPacket), info.sizeBytes);
    CopyToField(hdr.careerFolder, info.career);
    CopyToField(hdr.saveFileName, info.file);
    memcpy(buf.data(), &hdr, sizeof(hdr));
    NetManager::Get().SendRawToSlot(slot, CH_LOBBY, buf.data(), buf.size(), true);
    Log("PortSave: sent " + info.career + "/" + info.file + " (" + std::to_string(info.sizeBytes) + " bytes, " +
        (info.fromEngine ? "current save" : info.lastKnown ? "the save we play from" : "newest on disk - engine save unknown") + ", " +
        std::to_string(info.ageSeconds) + " s old) to Player " + std::to_string(slot + 1));
}

void PortSave::RequestHostSave(bool loadAfterDownload) {
    if (!NetManager::Get().IsClient() || !NetManager::Get().IsHandshaken()) return;
    m_loadAfterDownload = loadAfterDownload;
    NetManager::Get().SendToHost(CH_LOBBY, SaveStateRequestPacket{}, true);
    // me1-qa 003697: Get host save pressed while we wait for the host's first save: the host refuses it, so keep saying why we wait
    const bool waiting = m_awaitingSave && !m_awaitFellBack && m_hostWhere == HostMenuWhere::CantSaveHere;
#if ME_GAME == 1
    if (m_hostWhere == HostMenuWhere::MainMenu || m_hostWhere == HostMenuWhere::CharacterCreation) {   // v0.21.422: the host has no save to send there
        GameState::Get().SetStatus(m_hostWhere == HostMenuWhere::MainMenu ? "The host is at the main menu; you load when it loads a save." : "The host is creating a character; you join once the game starts.");
        return;
    }
#endif
    GameState::Get().SetStatus(waiting ? "The host's game can't save here yet; you join as soon as it can." : "Requested the host's save...");
}

void PortSave::OnHostSaveAdvertised(const std::string& career, const std::string& file, uint32_t size, uint32_t age) {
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

void PortSave::HandleSaveResponse(const uint8_t* data, size_t size) {
    // NetTransport already guaranteed: sender is the authenticated host, size matches header.
    SaveStateHeaderPacket hdr;
    memcpy(&hdr, data, sizeof(hdr));
    const uint8_t* bytes = data + sizeof(SaveStateHeaderPacket);
    const std::string career = SafeString(hdr.careerFolder);
    const std::string file = SafeString(hdr.saveFileName);

    if (!IsSafePathComponent(career) || !IsSafeSaveFileName(file)) {
        Log("PortSave: REJECTED save with unsafe name '" + career + "/" + file + "'");
        GameState::Get().SetStatus("Rejected a save file with an unsafe name from the host.");
        return;
    }
    if (!IsCareerSave(Widen(career), Widen(file))) {   // v0.19.8 (E2): never write over our own profile
        Log("PortSave: REJECTED the host's " + career + "/" + file + ": not a career save");
        GameState::Get().SetStatus("The host sent its game profile instead of a save; ask the host to save, then rejoin.");
        return;
    }
    if (size != sizeof(SaveStateHeaderPacket) + hdr.totalSizeBytes || Crc32(bytes, hdr.totalSizeBytes) != hdr.crc32) {
        Log("PortSave: REJECTED save " + file + ": CRC/size mismatch");
        GameState::Get().SetStatus("Host save arrived corrupted; request it again.");
        return;
    }

#if ME_GAME == 1
    // v0.21.305 (me1-qa 003620: asked twice 7 s apart, the client loaded the same save a second time as soon as the first load's world had
    // settled, and crashed in that second world): the same file again while its load still runs is dropped
    const std::string loadKey = career + "/" + file + "|" + std::to_string(hdr.crc32);
    if (m_loadAfterDownload && loadKey == m_lastLoadKey && (m_menuLoad.pending || m_loadCheck.active || !EngineBridge::Get().WorldSettled())) {
        m_loadAfterDownload = false;
        Log("PortSave: the host's " + career + "/" + file + " came again while we are still loading it: not loaded twice");
        return;
    }
    if (m_loadAfterDownload) m_lastLoadKey = loadKey;
#endif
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
            Log("PortSave: could not back up existing " + file + "; not overwriting it");
            GameState::Get().SetStatus("Could not back up your existing save; host save NOT written.");
            return;
        }
        Log("PortSave: backed up existing save to " + Narrow(backup));
    }

    std::wstring tmp = target + L".coop_tmp";
    {
        std::ofstream out(tmp.c_str(), std::ios::binary | std::ios::trunc);
        if (!out.write(reinterpret_cast<const char*>(bytes), hdr.totalSizeBytes)) {
            Log("PortSave: write failed for " + Narrow(tmp));
            return;
        }
    }
    if (!MoveFileExW(tmp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        Log("PortSave: could not move save into place");
        DeleteFileW(tmp.c_str());
        return;
    }

    Log("PortSave: wrote host save " + career + "/" + file + " (" + std::to_string(hdr.totalSizeBytes) + " bytes, CRC ok)");
    if (m_client.known && SameNoCase(career, m_client.career) && SameNoCase(file, m_client.file)) m_client.haveCopy = true;
    if (m_loadAfterDownload) {
        m_loadAfterDownload = false;
        // v0.21.291 (me1-qa 003561, ME1: a 'Get host save' load during a join's wait, then the 15 s fallback fetched and loaded the same
        // save again from the main menu): a load of the host's last save while we wait counts as the fallback; its next save still
        // brings us in
        if (m_awaitingSave && !m_awaitFellBack) {
            m_awaitFellBack = true;
            Log("PortSave: loading the host's last save while we wait for its new one (" + m_awaitWhy + "): no fallback load after it");
        }
        LoadNow(career, file, "Host save received.");
        return;
    }
    // Not "Resume": Resume loads this game's own last save, not this file (stage 3 run 2).
    GameState::Get().SetStatus("Host save received: " + career + "/" + file + ". Load it from Load Game.");
}

} // namespace ME3Coop
