// v0.21.405: see OpeningLE1.hpp. The save call was tried in RUNT 004566, 004571 and 004573 (probe earlysave).
#include "OpeningLE1.hpp"

#include <Windows.h>
#include <cctype>

#include "EngineBridge.hpp"
#include "PortGame.hpp"
#include "SdkLayout.hpp"
#include "Core/Log.hpp"

namespace ME3Coop::OpeningLE1 {
using namespace Sdk;

namespace {
constexpr int kOpeningSeen = 3497;   // GAME_START in BIOA_NOR10_01_DS1 tests it at every load of the level: not set = the opening plays
UObject* SaveGame() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* wi = eb.WorldInfo();
    UObject* save = (wi && eb.IsA(wi, "BioWorldInfo")) ? Field<UObject*>(wi, BioWorldInfo_CurrentGame) : nullptr;
    return save && eb.IsLiveObject(save) ? save : nullptr;
}
} // namespace

bool Plays() {
    EngineBridge& eb = EngineBridge::Get();
    const std::string& map = eb.MapName();
    static const char kMap[] = "bioa_pro00";
    if (map.size() != sizeof(kMap) - 1) return false;
    for (size_t i = 0; i < map.size(); ++i) if (std::tolower(static_cast<unsigned char>(map[i])) != kMap[i]) return false;
    UObject* t = PortGame::PlotTable();
    if (!t) return false;
    auto& bits = Field<TArray<uint32_t>>(t, GlobalVars_BoolVariables);
    if (bits.Count < 0 || bits.Count > 100000) return false;
    if (kOpeningSeen / 32 >= bits.Count) return true;   // the game reads a bool past the end as FALSE
    if (!IsValidReadPtr(bits.Data, bits.Count * 4u)) return false;
    return (bits.Data[kOpeningSeen / 32] & (1u << (kOpeningSeen % 32))) == 0;
}

float WorldSeconds() {
    UObject* wi = EngineBridge::Get().WorldInfo();
    return wi ? Field<float>(wi, WorldInfo_TimeSeconds) : 0.0f;
}

bool NewCareer(std::string& career, std::wstring& path, std::string& why) {
    UObject* save = SaveGame();
    career = save ? EngineBridge::FStringToUtf8(Field<FStringRaw>(save, BioSaveGame_CharacterID)) : std::string();
    if (career.empty() || career.find_first_of(" \"\\/.:*?") != std::string::npos) { why = "no usable career id ('" + career + "')"; return false; }
    for (char c : career) if (static_cast<unsigned char>(c) > 126) { why = "the career id isn't plain text"; return false; }
    const std::wstring wc(career.begin(), career.end());
    const std::wstring dir = SaveGameDirectoryW() + L"\\" + wc;
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((dir + L"\\*.pcsav").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) { FindClose(h); why = career + " already has a save"; return false; }
    const DWORD e = GetLastError();
    if (e != ERROR_FILE_NOT_FOUND && e != ERROR_PATH_NOT_FOUND) { why = career + "'s folder can't be read (" + std::to_string(e) + ")"; return false; }
    path = dir + L"\\" + wc + L"_AutoSave.pcsav";
    return true;
}

static bool FolderHasSaves(const std::string& career) {   // unknown counts as yes
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((SaveGameDirectoryW() + L"\\" + std::wstring(career.begin(), career.end()) + L"\\*.pcsav").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) { FindClose(h); return true; }
    const DWORD e = GetLastError();
    return e != ERROR_FILE_NOT_FOUND && e != ERROR_PATH_NOT_FOUND;
}

std::string TakeFreeId(const std::string& engineSave) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* save = SaveGame();
    auto id = [&] { return save ? EngineBridge::FStringToUtf8(Field<FStringRaw>(save, BioSaveGame_CharacterID)) : std::string(); };
    auto plain = [](const std::string& s) {
        if (s.size() < 3 || s.size() > 60) return false;
        for (char c : s) if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_' && c != '-') return false;
        return std::isdigit(static_cast<unsigned char>(s[s.size() - 1])) && std::isdigit(static_cast<unsigned char>(s[s.size() - 2]));
    };
    const std::string was = id();
    if (!plain(was) || !FolderHasSaves(was)) return "";
    std::string e = engineSave, w = was + "_";
    for (char& c : e) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    for (char& c : w) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (e.find(w) != std::string::npos) return "";   // we play a save of this career: it isn't new
    std::wstring name(was.begin(), was.end() - 2);
    std::string last = was;
    for (int i = 0; i < 40; ++i) {
        const int32_t n = static_cast<int32_t>(name.size()) + 1;
        Parms::NewCharacterProfile p{};
        p.sCharacterName = { name.data(), n, n };
        if (!eb.Call(save, "NewCharacterProfile", "BioSaveGame", &p)) return was + " already has saves the game doesn't know of, and the game gave no other number (call failed)";
        const std::string now = EngineBridge::FStringToUtf8(p.ReturnValue);
        if (!plain(now) || now == last) return was + " already has saves the game doesn't know of, and the game gave no other number ('" + now + "')";
        Field<FStringRaw>(save, BioSaveGame_CharacterID) = p.ReturnValue;   // as StartNewGameEx does; the old string is left (a few bytes)
        last = now;
        if (!FolderHasSaves(now)) return was + " already has saves the game doesn't know of: this new career becomes " + now;
    }
    return was + " already has saves the game doesn't know of; no free number in 40 tries, now " + last;
}

bool Save() {
    UObject* save = SaveGame();
    Parms::BioAutoSave p{};
    p.bForceSave = 1;
    p.bShowSavingGui = 1;   // without the sign the world stays on "players only" and every matinee stands (E4566-1)
    return save && EngineBridge::Get().Call(save, "AutoSave", "BioSaveGame", &p) && p.ReturnValue;
}

int SaveDone() {
    UObject* save = SaveGame();
    Parms::IsAutoSaveComplete c{};
    if (!save || !EngineBridge::Get().Call(save, "IsAutoSaveComplete", "BioSaveGame", &c) || !c.ReturnValue) return -1;
    return (Field<uint32_t>(save, BioSaveGame_Flags) & BioSaveGame_LastSaveSuccess) ? 1 : 0;
}
} // namespace ME3Coop::OpeningLE1
