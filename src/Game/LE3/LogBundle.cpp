#include "LogBundle.hpp"

#include <windows.h>

#include <cstdio>
#include <cstring>
#include <fstream>
#include <thread>

#include "Core/CrashDump.hpp"
#include "Core/GameInfo.hpp"
#include "Core/GameVersion.hpp"
#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Util/InstallInfo.hpp"
#include "Util/Validation.hpp"
#include "Util/ZipWriter.hpp"
#include "EngineBridge.hpp"
#include "GameState.hpp"

namespace ME3Coop {

namespace {
std::string Narrow(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

// Whole file (shared read: the logger keeps ME3LECoop.log open), or only its last maxBytes.
bool ReadFileShared(const std::wstring& path, std::vector<uint8_t>& out, uint32_t maxBytes, bool* truncated = nullptr) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    GetFileSizeEx(f, &size);
    uint64_t want = static_cast<uint64_t>(size.QuadPart);
    if (truncated) *truncated = want > maxBytes;
    if (want > maxBytes) {
        LARGE_INTEGER pos{};
        pos.QuadPart = static_cast<LONGLONG>(want - maxBytes);
        SetFilePointerEx(f, pos, nullptr, FILE_BEGIN);
        want = maxBytes;
    }
    out.resize(static_cast<size_t>(want));
    DWORD got = 0;
    const bool ok = want == 0 || (ReadFile(f, out.data(), static_cast<DWORD>(want), &got, nullptr) && got == want);
    CloseHandle(f);
    if (!ok) out.clear();
    return ok;
}

std::string Stamp() {
    SYSTEMTIME st;
    GetLocalTime(&st);
    char b[32];
    snprintf(b, sizeof(b), "%04u%02u%02u_%02u%02u%02u", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    return b;
}
} // namespace

LogBundle& LogBundle::Get() {
    static LogBundle instance;
    return instance;
}

void LogBundle::Initialize() {
    NetManager& net = NetManager::Get();
    net.RegisterHandler(PacketType::LogRequest, [this](uint8_t slot, const uint8_t*, size_t) {
        if (NetManager::Get().IsHost()) HandleRequest(slot);
    });
    net.RegisterHandler(PacketType::LogResponse, [this](uint8_t, const uint8_t* d, size_t n) {
        if (NetManager::Get().IsClient()) HandleResponse(d, n);
    });
}

void LogBundle::Request() {
    NetManager& net = NetManager::Get();
    if (m_waitingForHost) return;
    if (net.IsClient() && net.IsHandshaken() && !net.IsSimulated()) {
        net.SendToHost(CH_LOBBY, LogRequestPacket{}, true);
        m_waitingForHost = true;
        m_waitUntilMs = EngineBridge::NowMs() + 10000.0;
        Log("LogBundle: asked the host for its log");
        GameState::Get().SetStatus("Log bundle: waiting for the host's log...");
        return;
    }
    Write({}, net.IsClient() ? "simulated session: no host log" : "");
}

void LogBundle::Tick() {
    if (m_waitingForHost && EngineBridge::NowMs() > m_waitUntilMs) {
        m_waitingForHost = false;
        Log("LogBundle: the host didn't answer within 10 s; writing the bundle without its log");
        Write({}, "the host did not answer within 10 s");
    }
}

void LogBundle::HandleRequest(uint8_t fromSlot) {
    if (fromSlot == 0 || fromSlot >= kMaxPlayers) return;
    const double now = EngineBridge::NowMs();
    if (now - m_lastServedMs[fromSlot] < 10000.0) { Log("LogBundle: Player " + std::to_string(fromSlot + 1) + " asked again too soon"); return; }
    m_lastServedMs[fromSlot] = now;
    LogResponseHeader h{};
    std::vector<uint8_t> body;
    if (!GameState::Get().Settings().shareLogWithClients.load()) {
        h.refused = 1;
    } else {
        bool cut = false;
        ReadFileShared(LogDirectory() + L"\\" + SlotFilePrefixW() + L".log", body, kMaxLogBytes, &cut);
        h.truncated = cut ? 1 : 0;
    }
    h.totalSizeBytes = static_cast<uint32_t>(body.size());
    h.crc32 = body.empty() ? 0 : Crc32(body.data(), body.size());
    std::vector<uint8_t> buf(sizeof(h) + body.size());
    memcpy(buf.data(), &h, sizeof(h));
    if (!body.empty()) memcpy(buf.data() + sizeof(h), body.data(), body.size());
    NetManager::Get().SendRawToSlot(fromSlot, CH_LOBBY, buf.data(), buf.size(), true);
    Log("LogBundle: " + std::string(h.refused ? "refused to send" : "sent") + " our log to Player " + std::to_string(fromSlot + 1) +
        (h.refused ? " (sharing is off)" : " (" + std::to_string(body.size()) + " bytes" + (h.truncated ? ", last 2 MB" : "") + ")"));
}

void LogBundle::HandleResponse(const uint8_t* data, size_t size) {
    if (!m_waitingForHost) return;
    m_waitingForHost = false;
    LogResponseHeader h;
    memcpy(&h, data, sizeof(h));
    if (h.refused) { Write({}, "the host does not share its log"); return; }
    const uint8_t* bytes = data + sizeof(h);
    if (size != sizeof(h) + h.totalSizeBytes || (h.totalSizeBytes && Crc32(bytes, h.totalSizeBytes) != h.crc32)) {
        Write({}, "the host's log arrived damaged (CRC/size)");
        return;
    }
    Write(std::vector<uint8_t>(bytes, bytes + h.totalSizeBytes), h.truncated ? "last 2 MB of the host's log" : "");
}

std::string LogBundle::SessionText() {
    NetManager& net = NetManager::Get();
    EngineBridge& eb = EngineBridge::Get();
    const auto& c = GameState::Get().Settings();
    std::string s = ME_COOP_MOD_NAME " v" ME3LE_COOP_VERSION_STRING ", protocol " + std::to_string(ME3LE_COOP_PROTOCOL_VERSION) + "\n";
    s += "game: " + CheckGameVersion().ToString() + "\n";
    s += "map: " + eb.MapName() + (eb.InMission() ? " (mission)" : "") + "\n";
    s += std::string("role: ") + (net.IsHost() ? "host" : net.IsClient() ? "client" : "none") + (net.IsSimulated() ? " (simulated)" : "") +
         ", slot " + std::to_string(net.MySlot()) + ", clients " + std::to_string(net.ConnectedClientCount()) + "\n";
    s += "difficulty: " + std::string(EngineBridge::DifficultyName(eb.GetDifficulty())) + "\n";
    s += "DLC:";
    for (const DlcInfo& d : InstalledDlc()) {
        char crc[16];
        snprintf(crc, sizeof(crc), "%08X", d.tocCrc);
        s += " " + d.name + (IsOfficialDlc(d.name) ? "" : std::string("(mod ") + crc + ")");
    }
    s += "\nsettings:";
    auto b = [&](const char* n, const std::atomic<bool>& v) { s += std::string(" ") + n + "=" + (v.load() ? "1" : "0"); };
    auto i = [&](const char* n, const std::atomic<int>& v) { s += std::string(" ") + n + "=" + std::to_string(v.load()); };
    b("enemyAuthority", c.enemyAuthority); b("hideOrphanEnemies", c.hideOrphanEnemies); b("enemyStandIns", c.enemyStandIns); b("autoFollowMap", c.autoFollowMap);
    b("autoLoadHostSave", c.autoLoadHostSave); b("kismetSync", c.kismetSync); b("hostRevive", c.hostRevive);
    b("medigelRevive", c.medigelRevive); b("downedRagdoll", c.downedRagdoll); i("bleedOutSeconds", c.bleedOutSeconds);
    i("squadRegenDelaySec", c.squadRegenDelaySec); i("squadRegenRefillSec", c.squadRegenRefillSec);   // v0.18.6 (D-b)
    b("extraPowers", c.extraPowers); i("extraPowerMax", c.extraPowerMax);   // v0.18.10 (B4)
    b("noPauseInCoop", c.noPauseInCoop); b("streamingSync", c.streamingSync); b("doorSync", c.doorSync);
    b("cinematicMirror", c.cinematicMirror); b("dialogueMirror", c.dialogueMirror); b("powerHotkeys", c.powerHotkeys);
    b("useHostDifficulty", c.useHostDifficulty); b("hideClientWheel", c.hideClientWheel); b("showNameTags", c.showNameTags);
    b("showHealthRows", c.showHealthRows); b("chatEnabled", c.chatEnabled); b("padEnabled", c.padEnabled);
    b("enemyScaling", c.enemyScaling); i("enemyHealthPct", c.enemyHealthPct); i("enemyDamagePct", c.enemyDamagePct);
    b("requireMatchingMods", c.requireMatchingMods); b("shareLogWithClients", c.shareLogWithClients);
    s += "\n";
    return s;
}

// Game thread: gather paths and session text; a worker thread reads the files and writes the zip.
void LogBundle::Write(std::vector<uint8_t> hostLog, const std::string& hostNote) {
    const std::wstring dir = LogDirectory();
    const std::wstring pfxW = SlotFilePrefixW();
    const std::string pfxA = SlotFilePrefix();
    std::string session = SessionText();
    if (!hostNote.empty()) session += "host log: " + hostNote + "\n";
    const std::wstring dump = CrashDump::NewestDump();
    const std::string stamp = Stamp();
    std::thread([dir, pfxW, pfxA, dump, stamp, session, hostLog = std::move(hostLog)]() mutable {
        std::vector<ZipEntry> files;
        auto add = [&](const std::wstring& path, const std::string& name) {
            ZipEntry e;
            e.name = name;
            if (ReadFileShared(path, e.data, 256u * 1024u * 1024u)) files.push_back(std::move(e));
        };
        add(dir + L"\\" + pfxW + L".log", pfxA + ".log");
        add(dir + L"\\" + pfxW + L".prev.log", pfxA + ".prev.log");
        add(dir + L"\\bink2w64_proxy.log", "bink2w64_proxy.log");
        if (!dump.empty()) {
            const std::wstring file = dump.substr(dump.find_last_of(L'\\') + 1);
            add(dump, Narrow(file));
            const std::wstring txt = dump.substr(0, dump.size() - 4) + L".crash.txt";
            add(txt, Narrow(file.substr(0, file.size() - 4)) + ".crash.txt");
        }
        if (!hostLog.empty()) files.push_back({ "host/" ME_COOP_MOD_NAME ".log", std::move(hostLog) });
        files.push_back({ "session.txt", std::vector<uint8_t>(session.begin(), session.end()) });
        SYSTEMTIME st;                           // MS-DOS stamp for every entry (Cowork: entries said 2024-01-01)
        GetLocalTime(&st);
        const uint16_t dosDate = static_cast<uint16_t>(((st.wYear - 1980) << 9) | (st.wMonth << 5) | st.wDay);
        const uint16_t dosTime = static_cast<uint16_t>((st.wHour << 11) | (st.wMinute << 5) | (st.wSecond / 2));
        const std::vector<uint8_t> zip = BuildStoredZip(files, dosDate, dosTime);
        const std::wstring out = dir + L"\\" + pfxW + L"_bundle_" + std::wstring(stamp.begin(), stamp.end()) + L".zip";
        std::ofstream f(out.c_str(), std::ios::binary | std::ios::trunc);
        const bool ok = f && f.write(reinterpret_cast<const char*>(zip.data()), static_cast<std::streamsize>(zip.size()));
        Log("LogBundle: " + std::string(ok ? "wrote " : "could NOT write ") + Narrow(out) + " (" + std::to_string(files.size()) +
            " files, " + std::to_string(zip.size() / 1024) + " KB)");
        GameState::Get().SetStatus(ok ? "Log bundle written: " + Narrow(out) : "Could not write the log bundle (see log).");
    }).detach();
}

} // namespace ME3Coop
