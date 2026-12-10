#include <Windows.h>
#include <MinHook.h>

#include "Config.hpp"
#include "Util/InstallInfo.hpp"
#include "CrashDump.hpp"
#include "EngineBridge.hpp"
#include "GameLayer.hpp"
#include "GameState.hpp"
#include "LevelData.hpp"
#include "Network/PacketDefs.hpp"
#include "GameVersion.hpp"
#include "Hooks.hpp"
#include "Core/GameInfo.hpp"
#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Network/SteamService.hpp"

using namespace ME3Coop;

static DWORD WINAPI CoopInitThread(LPVOID) {
    SetThreadTag('I');
    const int coopSlot = GetCoopSlot();
    Log("==== " ME_COOP_MOD_NAME " v" ME3LE_COOP_VERSION_STRING " (protocol " + std::to_string(ME3LE_COOP_PROTOCOL_VERSION) +
        ", game " + std::to_string(GameInfo::kGameId) + ", slot " + std::to_string(coopSlot) +
        ", pid " + std::to_string(GetCurrentProcessId()) + ") starting ====");

    // Tier 2 rename (DECISIONS 706e3426): an old-name copy of the mod loaded in the same process (a hand install that left
    // ASI\\<old>.asi beside this one) would hook everything twice and crash. This copy then does nothing; the old one runs
    // alone. The loader loads both before either init thread gets here.
    if (GameInfo::kModRenamed && GetModuleHandleW((std::wstring(GameInfo::kOldModNameW) + L".asi").c_str())) {
        Log(std::string("Another copy of the mod, ") + GameInfo::kOldModName + ".asi, is loaded too: this one (" +
            GameInfo::kModName + ".asi) stays inactive. Delete ASI\\" + GameInfo::kOldModName + ".asi.");
        const std::wstring text = std::wstring(L"Two copies of the co-op mod are installed: ") + GameInfo::kModNameW +
            L".asi and the older " + GameInfo::kOldModNameW + L".asi.\n\nThe older one runs this time. Close the game and delete "
            L"Binaries\\Win64\\ASI\\" + GameInfo::kOldModNameW + L".asi (or run the installer again).";
        MessageBoxW(nullptr, text.c_str(), L"Extranet Co-op", MB_OK | MB_ICONWARNING | MB_TOPMOST | MB_SETFOREGROUND);
        return 0;
    }

    GameVersionResult v = CheckGameVersion();
    Log("Game executable: " + std::string(v.isTargetGame ? "" : "NOT ") + GameInfo::kExeName + ", version " + v.ToString());
    if (!v.isTargetGame) {
        Log(std::string("Not ") + GameInfo::kGameTitle + " LE - the co-op mod stays inactive.");
        return 0;
    }
    const bool engineHooksAllowed = v.matches || v.overridden;
    if (!engineHooksAllowed) {
        Log("Unsupported game version. Engine offsets are only verified for 2.0.0.48602, so engine hooks are "
            "DISABLED to avoid crashes. Create " ME_COOP_MOD_NAME ".ignoreversion next to " + std::string(GameInfo::kExeName) +
            " to force them on.");
    }

    MH_STATUS mh = MH_Initialize();
    if (mh != MH_OK && mh != MH_ERROR_ALREADY_INITIALIZED) {
        Log("MinHook failed to initialize (" + std::to_string(mh) + "); co-op disabled.");
        return 0;
    }

    CrashDump::Install();                       // v0.6.0: our dump + .crash.txt, then the previous filter
    // v0.18.4 (WORKLIST_2026-10-20d S1.3): a dump when the game thread stops ticking for 10 s in a settled world
    CrashDump::StartStallWatch([] { return EngineBridge::Get().MsSinceLastTick(); }, [] { return EngineBridge::Get().WorldSettled(); });
    Config::Load();                             // v0.6.0: key/gamepad bindings from <Mod>.ini (Tier 2: the old <Mod>.ini carried over)
    LevelData::Load();                          // census #3 (ME3 v0.18.94, all games): the built-in level data, or <Mod>.leveldata.tsv
    InstalledDlc();                             // v0.6.0: reads and logs the DLC/mod list once, at startup
    // v0.18.33 (WORKLIST_2026-10-28c F1): Present is taken from the game's own swap chain, so the factory hook goes in
    // before anything slower (Steam) and before the game makes its device.
    Hooks::Get().Initialize();

    // Packet handlers are registered before any network activity can happen.
    GameLayer::Initialize();                // v0.16.0: the game layer's modules (ME3: Game/LE3/GameLayer.cpp)

    // v0.12.0: optional Steam networking (before the overlay starts, so its name box gets the Steam name).
    // Secondary slots on the same PC share one Steam client/account, so they disable Steam P2P and join over 127.0.0.1.
    if (coopSlot >= 2) {
        GameState::Get().Settings().steamNetworking.store(false);
        SaveGameDirectoryW();                   // ensure Save_Slot<N> directory and profile are seeded
        Log("Multi-instance slot " + std::to_string(coopSlot) + ": Steam P2P disabled (join over 127.0.0.1); using isolated Save_Slot" +
            std::to_string(coopSlot) + " folder");
    } else if (GameState::Get().Settings().steamNetworking.load() && SteamService::Get().Init()) {
        const std::string persona = SteamService::Get().PersonaName();
        if (!persona.empty() && NetManager::Get().NameIsDefault()) NetManager::Get().SetLocalName(persona);
    }

    if (!engineHooksAllowed) {
        GameState::Get().SetStatus("Unsupported game version " + v.ToString() + ": co-op disabled (see log).");
        return 0;
    }

    // GObjects is populated a few seconds into startup.
    for (int i = 0; i < 2400; ++i) {           // up to 10 minutes
        if (EngineBridge::Get().TryInstallProcessEventHook()) break;
        Sleep(250);
    }
    if (!EngineBridge::Get().IsHooked()) Log("ProcessEvent hook could not be installed; co-op disabled.");
    return 0;
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved) {
    switch (reason) {
    case DLL_PROCESS_ATTACH:
        DisableThreadLibraryCalls(module);
        if (HANDLE t = CreateThread(nullptr, 0, CoopInitThread, nullptr, 0, nullptr)) CloseHandle(t);
        break;
    case DLL_PROCESS_DETACH:
        // reserved != nullptr: the process is exiting. Other threads are already gone and the
        // loader lock is held; touching MinHook or sockets here can deadlock, so do nothing.
        if (reserved == nullptr) {
            Hooks::Get().Shutdown();
            MH_DisableHook(MH_ALL_HOOKS);
        }
        break;
    }
    return TRUE;
}
