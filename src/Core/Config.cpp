#include "Config.hpp"
#include "Core/GameInfo.hpp"

#include <windows.h>

#include <atomic>
#include <cwchar>
#include <mutex>
#include <string>
#include <vector>

#include "GameState.hpp"
#include "Util/KeyNames.hpp"
#include "Log.hpp"

namespace ME3Coop {
namespace Config {

namespace {
std::mutex g_mutex;
NetSim g_netSim;   // v0.21.26 (automation plan item 6), under g_mutex

struct KeyEntry { const wchar_t* name; std::atomic<uint32_t>* value; };

std::vector<KeyEntry> KeyEntries() {
    CoopSettings& c = GameState::Get().Settings();
    return {
        { L"Overlay", &c.keyOverlay }, { L"Overlay2", &c.keyOverlay2 }, { L"Use", &c.keyUse },
        { L"Ping", &c.keyPing }, { L"Chat", &c.keyChat },
        { L"Power1", &c.keyPower[0] }, { L"Power2", &c.keyPower[1] }, { L"Power3", &c.keyPower[2] }, { L"Power4", &c.keyPower[3] },
        { L"HubAccept", &c.keyHubAccept }, { L"HubDecline", &c.keyHubDecline },   // v0.18.2 (P6)
        { L"SquadMenu", &c.keySquadMenu },                                         // v0.18.5 (S1)
    };
}

std::wstring Widen(const std::string& s) { return std::wstring(s.begin(), s.end()); }
std::string Narrow(const wchar_t* w) {
    std::string s;
    for (; *w; ++w) s += static_cast<char>(*w < 128 ? *w : '?');
    return s;
}

void HereMarker() {}
} // namespace

std::wstring Path() {
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&HereMarker), &self);
    wchar_t path[MAX_PATH] = {0};
    GetModuleFileNameW(self, path, MAX_PATH);
    std::wstring p(path);
    const size_t slash = p.find_last_of(L"\\/");
    return (slash == std::wstring::npos ? std::wstring(L".") : p.substr(0, slash)) + L"\\" ME_COOP_MOD_NAME_W L".ini";
}

unsigned PlainDigitClashes() {
    unsigned mask = 0;
    for (const KeyEntry& e : KeyEntries()) {
        const uint32_t k = e.value->load();
        if (k >= '1' && k <= '6') mask |= 1u << (k - '1');   // no modifier bits: a plain digit
    }
    return mask;
}

void Load() {
    std::lock_guard<std::mutex> lk(g_mutex);
    const std::wstring ini = Path();
    // Tier 2 rename (DECISIONS 706e3426): a player's old <old>.ini (key and pad bindings) is copied to the new name once, when
    // the new one doesn't exist yet; the old file stays (a rollback still finds it). The installer does the same.
    if (GameInfo::kModRenamed && GetFileAttributesW(ini.c_str()) == INVALID_FILE_ATTRIBUTES) {
        const std::wstring old = ini.substr(0, ini.find_last_of(L"\\/") + 1) + GameInfo::kOldModNameW + L".ini";
        if (GetFileAttributesW(old.c_str()) != INVALID_FILE_ATTRIBUTES && CopyFileW(old.c_str(), ini.c_str(), TRUE))
            Log(std::string("Config: carried the settings over from ") + GameInfo::kOldModName + ".ini");
    }
    CoopSettings& c = GameState::Get().Settings();
    int written = 0, bad = 0;
    auto readOrDefault = [&](const wchar_t* section, const wchar_t* key, const std::string& def) {
        wchar_t buf[64] = {0};
        GetPrivateProfileStringW(section, key, L"\x01", buf, 64, ini.c_str());
        if (buf[0] == 0x01) { WritePrivateProfileStringW(section, key, Widen(def).c_str(), ini.c_str()); ++written; return def; }
        return Narrow(buf);
    };
    for (const KeyEntry& e : KeyEntries()) {
        const std::string text = readOrDefault(L"Keys", e.name, KeyName(e.value->load()));
        uint32_t k = 0;
        if (ParseKey(text, k)) e.value->store(k);
        else { ++bad; Log("Config: [Keys] " + Narrow(e.name) + "=" + text + " is not a key name; keeping " + KeyName(e.value->load())); }
    }
    // v0.11.1 (user request): Use follows the game's action key ("Game"). Inis written before kept the old
    // default "Space"; switch that once, recorded in [Migrations] so a Space chosen later stays.
    {
        wchar_t mig[8] = {0};
        GetPrivateProfileStringW(L"Migrations", L"UseFollowsGame", L"", mig, 8, ini.c_str());
        if (mig[0] == 0) {
            if (c.keyUse.load() == 0x20) {
                c.keyUse.store(kKeyFollowGame);
                WritePrivateProfileStringW(L"Keys", L"Use", L"Game", ini.c_str());
                Log("Config: [Keys] Use=Space (the old default) is now Use=Game (follows the game's action key)");
            }
            WritePrivateProfileStringW(L"Migrations", L"UseFollowsGame", L"1", ini.c_str());
        }
    }
#if ME_GAME == 1
    // ME1 v0.21.322 (the user, 22 Dec: G stays the grenade key, the ping gets another): every ini written before holds the old default
    // Ping=G; switched once, so a G chosen later stays.
    {
        wchar_t mig[8] = {0};
        GetPrivateProfileStringW(L"Migrations", L"PingOffGrenadeKey", L"", mig, 8, ini.c_str());
        if (mig[0] == 0) {
            if (c.keyPing.load() == 'G') {
                c.keyPing.store(kDefaultPingKey);
                WritePrivateProfileStringW(L"Keys", L"Ping", Widen(KeyName(kDefaultPingKey)).c_str(), ini.c_str());
                Log("Config: [Keys] Ping=G (the old default, ME1's grenade key) is now Ping=" + KeyName(kDefaultPingKey));
            }
            WritePrivateProfileStringW(L"Migrations", L"PingOffGrenadeKey", L"1", ini.c_str());
        }
    }
#endif
    const std::string enabled = readOrDefault(L"Gamepad", L"Enabled", c.padEnabled.load() ? "1" : "0");
    c.padEnabled.store(enabled != "0");
    struct { const wchar_t* name; std::atomic<uint32_t>* value; } pads[] = { { L"Use", &c.padUse }, { L"Ping", &c.padPing } };
    for (auto& p : pads) {
        const std::string text = readOrDefault(L"Gamepad", p.name, PadButtonName(static_cast<uint16_t>(p.value->load())));
        uint16_t m = 0;
        if (ParsePadButton(text, m)) p.value->store(m);
        else { ++bad; Log("Config: [Gamepad] " + Narrow(p.name) + "=" + text + " is not a button name"); }
    }
    // v0.10.1 (Cowork fix 4): drop entries this version doesn't know (e.g. the old Revive= lines from
    // before v0.8.1), so the file only lists what works.
    int dropped = 0;
    auto dropUnknown = [&](const wchar_t* section, const std::vector<std::wstring>& known) {
        std::vector<wchar_t> names(4096, 0);
        const DWORD n = GetPrivateProfileStringW(section, nullptr, L"", names.data(), static_cast<DWORD>(names.size()), ini.c_str());
        std::vector<std::wstring> stale;
        for (const wchar_t* k = names.data(); k < names.data() + n && *k; k += wcslen(k) + 1) {
            bool ok = false;
            for (const std::wstring& w : known) if (_wcsicmp(w.c_str(), k) == 0) { ok = true; break; }
            if (!ok) stale.emplace_back(k);
        }
        for (const std::wstring& k : stale) {
            WritePrivateProfileStringW(section, k.c_str(), nullptr, ini.c_str());
            Log("Config: removed unknown [" + Narrow(section) + "] " + Narrow(k.c_str()) + "=");
            ++dropped;
        }
    };
    std::vector<std::wstring> keyNames;
    for (const KeyEntry& e : KeyEntries()) keyNames.emplace_back(e.name);
    dropUnknown(L"Keys", keyNames);
    dropUnknown(L"Gamepad", { L"Enabled", L"Use", L"Ping" });
    std::string summary;
    for (const KeyEntry& e : KeyEntries()) summary += " " + Narrow(e.name) + "=" + KeyName(e.value->load());
    if (const unsigned clash = PlainDigitClashes()) {   // v0.18.2 (P7): votes use plain 1-6 in conversations, except these
        std::string digits;
        for (int i = 0; i < 6; ++i) if (clash & (1u << i)) digits += (digits.empty() ? "" : ", ") + std::to_string(i + 1);
        Log("Config: [Keys] binds a plain " + digits + "; dialogue votes keep Ctrl+" + digits + " for " + (digits.size() > 1 ? "those" : "that"));
    }
    {   // v0.21.26 (automation plan item 6): network conditioning for tests; read only, absent = off
        NetSim n;
        n.latencyMs = GetPrivateProfileIntW(L"Net", L"SimLatencyMs", 0, ini.c_str());
        n.jitterMs = GetPrivateProfileIntW(L"Net", L"SimJitterMs", 0, ini.c_str());
        n.lossPct = static_cast<float>(GetPrivateProfileIntW(L"Net", L"SimLossPct", 0, ini.c_str()));
        g_netSim = n;
        if (n.latencyMs || n.jitterMs || n.lossPct > 0)
            Log("Config: [Net] network conditioning ON for this copy: latency " + std::to_string(n.latencyMs) + " ms, jitter " +
                std::to_string(n.jitterMs) + " ms, loss " + std::to_string(static_cast<int>(n.lossPct)) + "% (test setting)");
    }
    Log("Config: " + Narrow(ini.c_str()) + (written ? " (" + std::to_string(written) + " defaults written)" : "") +
        (bad ? " (" + std::to_string(bad) + " bad entries)" : "") + (dropped ? " (" + std::to_string(dropped) + " unknown entries removed)" : "") + ":" + summary + " pad=" + (c.padEnabled.load() ? "on" : "off") +
        " padUse=" + PadButtonName(static_cast<uint16_t>(c.padUse.load())) + " padPing=" + PadButtonName(static_cast<uint16_t>(c.padPing.load())));
}

bool FullHangDump() { return GetPrivateProfileIntW(L"Debug", L"FullHangDump", 0, Path().c_str()) != 0; }

NetSim NetConditioning() { std::lock_guard<std::mutex> lk(g_mutex); return g_netSim; }

void Save() {
    std::lock_guard<std::mutex> lk(g_mutex);
    const std::wstring ini = Path();
    CoopSettings& c = GameState::Get().Settings();
    for (const KeyEntry& e : KeyEntries()) WritePrivateProfileStringW(L"Keys", e.name, Widen(KeyName(e.value->load())).c_str(), ini.c_str());
    WritePrivateProfileStringW(L"Gamepad", L"Enabled", c.padEnabled.load() ? L"1" : L"0", ini.c_str());
    WritePrivateProfileStringW(L"Gamepad", L"Use", Widen(PadButtonName(static_cast<uint16_t>(c.padUse.load()))).c_str(), ini.c_str());
    WritePrivateProfileStringW(L"Gamepad", L"Ping", Widen(PadButtonName(static_cast<uint16_t>(c.padPing.load()))).c_str(), ini.c_str());
    // v0.8.1: the revive bindings are gone (medi-gel only); drop their old entries.
    WritePrivateProfileStringW(L"Keys", L"Revive", nullptr, ini.c_str());
    WritePrivateProfileStringW(L"Gamepad", L"Revive", nullptr, ini.c_str());
    Log("Config: bindings saved to " + Narrow(ini.c_str()));
}

} // namespace Config
} // namespace ME3Coop
