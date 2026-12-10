#pragma once
// v0.16.0 (ME1/ME2 port, step 2): everything outside the game layer that differs between the three builds.
// ME_GAME comes from the build (build_asi.ps1 -Game LE1|LE2|LE3, CMake ME_GAME): 1, 2 or 3; default 3.
// The LE3 values are exactly what v0.15.1 hard-coded, so the ME3 build behaves as before.

#include <cstdint>

#ifndef ME_GAME
#define ME_GAME 3
#endif

namespace ME3Coop {
namespace GameInfo {

#if ME_GAME == 3
constexpr uint8_t kGameId = 3;
#define ME_COOP_MOD_NAME "ExtranetCoop_ME3"     // the Tier 2 rename (ME3 v0.21.1, DECISIONS 706e3426)
#define ME_COOP_MOD_NAME_W L"ExtranetCoop_ME3"
#define ME_COOP_OLD_MOD_NAME "ME3LECoop"     // the name before the Tier 2 rename (DECISIONS 706e3426): migration only
#define ME_COOP_OLD_MOD_NAME_W L"ME3LECoop"
constexpr const wchar_t* kExeNameLower = L"masseffect3.exe";
constexpr const char* kExeName = "MassEffect3.exe";
constexpr const char* kGameTitle = "Mass Effect 3";
constexpr const char* kShortTitle = "Extranet Co-op (ME3)";   // Steam rich presence (the mod's name, the user 12 Nov)
constexpr const char* kOverlayTitle = "Extranet Co-op (ME3)";   // the overlay window title
constexpr const char* kSteamJoinPrefix = "+me3coop_join ";
constexpr const char* kSessionSalt = "ME3LECoop-session-v1";
constexpr const wchar_t* kDummyWindowClass = L"ME3CoopDummy";
constexpr uint16_t kDefaultPort = 7777;
#elif ME_GAME == 2
constexpr uint8_t kGameId = 2;
#define ME_COOP_MOD_NAME "ExtranetCoop_ME2"      // v0.21.0: the Tier 2 rename (DECISIONS 706e3426)
#define ME_COOP_MOD_NAME_W L"ExtranetCoop_ME2"
#define ME_COOP_OLD_MOD_NAME "ME2LECoop"     // the name before the Tier 2 rename (DECISIONS 706e3426): migration only
#define ME_COOP_OLD_MOD_NAME_W L"ME2LECoop"
constexpr const wchar_t* kExeNameLower = L"masseffect2.exe";
constexpr const char* kExeName = "MassEffect2.exe";
constexpr const char* kGameTitle = "Mass Effect 2";
constexpr const char* kShortTitle = "Extranet Co-op (ME2)";
constexpr const char* kOverlayTitle = "Extranet Co-op (ME2)";   // the overlay window title
constexpr const char* kSteamJoinPrefix = "+me2coop_join ";
constexpr const char* kSessionSalt = "ME2LECoop-session-v1";
constexpr const wchar_t* kDummyWindowClass = L"ME2CoopDummy";
constexpr uint16_t kDefaultPort = 7782;
#elif ME_GAME == 1
constexpr uint8_t kGameId = 1;
#define ME_COOP_MOD_NAME "ExtranetCoop_ME1"      // v0.21.1: the Tier 2 rename (DECISIONS 706e3426)
#define ME_COOP_MOD_NAME_W L"ExtranetCoop_ME1"
#define ME_COOP_OLD_MOD_NAME "ME1LECoop"     // the name before the Tier 2 rename (DECISIONS 706e3426): migration only
#define ME_COOP_OLD_MOD_NAME_W L"ME1LECoop"
constexpr const wchar_t* kExeNameLower = L"masseffect1.exe";
constexpr const char* kExeName = "MassEffect1.exe";
constexpr const char* kGameTitle = "Mass Effect";
constexpr const char* kShortTitle = "Extranet Co-op (ME1)";
constexpr const char* kOverlayTitle = "Extranet Co-op (ME1)";   // the overlay window title
constexpr const char* kSteamJoinPrefix = "+me1coop_join ";
constexpr const char* kSessionSalt = "ME1LECoop-session-v1";
constexpr const wchar_t* kDummyWindowClass = L"ME1CoopDummy";
constexpr uint16_t kDefaultPort = 7781;
#else
#error "ME_GAME must be 1, 2 or 3"
#endif

// File names: <Mod>.log, .prev.log, .ini, .ignoreversion, .probe.txt, ... (string literals, so they concatenate).
constexpr const char* kModName = ME_COOP_MOD_NAME;
constexpr const wchar_t* kModNameW = ME_COOP_MOD_NAME_W;
// Tier 2 rename (13 Nov 2026, DECISIONS 706e3426; docs/LE3/PLAN_tier2_rename_2026-11-13.md): each game's ME_COOP_MOD_NAME
// becomes ExtranetCoop_ME<n> when its Code session flips it. The old name is used only to migrate: the two-ASI guard
// (DllMain), the .ini carried over (Config). Both do nothing while the two names are the same.
constexpr const char* kOldModName = ME_COOP_OLD_MOD_NAME;
constexpr const wchar_t* kOldModNameW = ME_COOP_OLD_MOD_NAME_W;
constexpr bool SameName(const char* a, const char* b) {
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}
constexpr bool kModRenamed = !SameName(ME_COOP_MOD_NAME, ME_COOP_OLD_MOD_NAME);

inline const char* GameName(uint8_t id) {
    switch (id) {
    case 1: return "Mass Effect";
    case 2: return "Mass Effect 2";
    case 3: return "Mass Effect 3";
    default: return "an unknown game";
    }
}

} // namespace GameInfo
} // namespace ME3Coop
