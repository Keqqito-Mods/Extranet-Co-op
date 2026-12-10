#include "GameState.hpp"

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "EngineBridge.hpp"
#include "GameLayer.hpp"
#include "Util/Validation.hpp"

namespace ME3Coop {

GameState& GameState::Get() {
    static GameState instance;
    return instance;
}

void GameState::SetStatus(const std::string& msg) {
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_status = msg;
        ++m_statusSeq;
    }
    Log("Status: " + msg);
}

uint32_t GameState::StatusSeq(std::string* text) const {
    std::lock_guard<std::mutex> lk(m_mutex);
    if (text) *text = m_status;
    return m_statusSeq;
}

void GameState::SetWarning(uint8_t slot, const std::string& text) {
    if (slot >= kMaxPlayers) return;
    std::lock_guard<std::mutex> lk(m_mutex);
    m_warnings[slot] = text;
}

void GameState::ClearWarnings() {
    std::lock_guard<std::mutex> lk(m_mutex);
    for (auto& w : m_warnings) w.clear();
}

static std::string JoinWarnings(const std::string (&w)[kMaxPlayers]) {
    std::string out;
    for (uint8_t s = 0; s < kMaxPlayers; ++s) {
        if (w[s].empty()) continue;
        if (!out.empty()) out += "\n";
        out += w[s];
    }
    return out;
}

void GameState::PublishFromGameThread() {
    EngineBridge& eb = EngineBridge::Get();
    NetManager& net = NetManager::Get();

    GameSnapshot s;
    s.gameThreadAlive = true;
    s.hooked = eb.IsHooked();
    s.mapName = eb.MapName();
    s.inGame = eb.InGame();
    s.inMission = eb.InMission();

    s.role = static_cast<int>(net.Role());
    s.connected = net.IsHost() ? net.ConnectedClientCount() > 0 : net.IsHandshaken();
    s.mySlot = net.MySlot();
    s.rttMs = net.RoundTripMs();
    for (uint8_t i = 0; i < kMaxPlayers; ++i) s.slotConnected[i] = net.IsSlotReady(i);
    s.rejectedPackets = net.RejectedPackets();

    GameLayer::FillSnapshot(s);   // v0.16.0: the game layer fills the rest (squad, combat, saves, HUD...)

    std::lock_guard<std::mutex> lk(m_mutex);
    s.statusMessage = m_status;
    s.sessionWarning = JoinWarnings(m_warnings);
    m_snapshot = std::move(s);
}

GameSnapshot GameState::Read() const {
    std::lock_guard<std::mutex> lk(m_mutex);
    GameSnapshot s = m_snapshot;
    s.statusMessage = m_status;
    s.sessionWarning = JoinWarnings(m_warnings);
    s.gameThreadAlive = EngineBridge::Get().MsSinceLastTick() < 2000.0;
    s.hooked = EngineBridge::Get().IsHooked();
    return s;
}

} // namespace ME3Coop
