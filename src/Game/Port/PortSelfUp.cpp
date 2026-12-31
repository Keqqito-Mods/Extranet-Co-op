// PortSelfUp: see the header.
#include "PortSelfUp.hpp"

#include <algorithm>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "GameState.hpp"
#include "PortBorrow.hpp"
#include "PortGame.hpp"
#include "PortRevive.hpp"
#include "PortSolo.hpp"
#include "PortSquad.hpp"
#include "SdkLayout.hpp"

namespace ME3Coop {
using namespace Sdk;

namespace {
constexpr double kUpMs = 15000.0;
constexpr double kRetryMs = 2000.0;
constexpr double kShowMs = 3000.0;    // client: this long past the 15 s the box goes, e.g. after the host's game over (E323-2)
}

PortSelfUp& PortSelfUp::Get() { static PortSelfUp s; return s; }

void PortSelfUp::OnSessionEnded() {
    for (Down& d : m_down) d = Down{};
    m_mySinceMs = 0;
    m_hostSaid = false;
}

void PortSelfUp::Tick() {
    NetManager& net = NetManager::Get();
    EngineBridge& eb = EngineBridge::Get();
    if (eb.WorldEpoch() != m_epoch) { m_epoch = eb.WorldEpoch(); OnSessionEnded(); }   // nothing of the last world is read again
    if (!net.IsActive() || !eb.InGame() || !eb.InMission() || !eb.WorldSettled() || PortGame::GameOver()) { OnSessionEnded(); return; }
    const double now = EngineBridge::NowMs();
    if (net.IsHost()) HostTick(now); else ClientTick(now);
}

// The same question on both sides: the host asks its own game, a client what the host's vitals and roster said
bool PortSelfUp::HostCantHelp(std::string& why) const {
    EngineBridge& eb = EngineBridge::Get();
    const PortRevive& rv = PortRevive::Get();
    if (NetManager::Get().IsHost()) {
        APawn* shep = eb.PlayerPawn();
        if (rv.HostDowned() || (shep && eb.IsA(shep, "BioPawn") && eb.IsDead(shep))) why = "the host is down too";
        else if (PortGame::SpecialSectionName(eb.CurrentGameMode()) || (shep && !eb.IsA(shep, "BioPawn"))) why = "the host is in a vehicle or special section";
        else if (const PortGame::SoloSupport* su = PortGame::GetSoloSupport(); su && su->hostCanRaise) return shep && !su->hostCanRaise(shep, why);
#if ME_GAME == 2
        else if (const float gel = PortGame::SquadMedigel(); gel >= 0.0f && gel < 1.0f) why = "the squad has no medi-gel";
#endif
        else return false;
        return true;
    }
    if (rv.HostDownSeen()) why = "the host is down too";
    else if (PortSquad::Get().HostSpecialMode() != 0) why = "the host is in a vehicle or special section";
    else if (m_hostSaid) why = "the host's Shepard can't get you up now";
#if ME_GAME == 2
    else if (rv.HostMedigelSeen(EngineBridge::NowMs()) == 0) why = "the squad has no medi-gel";
#endif
    else return false;
    return true;
}

void PortSelfUp::HostTick(double now) {
    EngineBridge& eb = EngineBridge::Get();
    PortSquad& sq = PortSquad::Get();
    const PortGame::SoloSupport* su = PortGame::GetSoloSupport();
    if (!su || !su->raise || PortSolo::Get().On()) { for (Down& d : m_down) d = Down{}; return; }   // the solo test mode has its own 15 s
    for (uint8_t s = 1; s < kMaxPlayers; ++s) {
        Down& d = m_down[s];
        const uint8_t id = sq.ClaimOf(s);
        APawn* p = NetManager::Get().IsSlotReady(s) && id && !PortBorrow::Get().IsLent(s) ? sq.FindCompanion(id) : nullptr;
        const std::string who = "PortSelfUp: Player " + std::to_string(s + 1) + "'s ";
        if (!p || !eb.IsLiveObject(p) || eb.IsPendingKill(p) || !eb.IsDownOrDead(p)) {
            if (d.pawn && d.pawn == p && d.sinceMs > 0 && m_logs++ < 200)
                Log(who + eb.NameWithNumber(p) + " is up again " + std::to_string(static_cast<int>((now - d.sinceMs) / 1000.0)) + " s after the wait began" +
                    (d.asks ? "" : " (not by us)"));
            d = Down{};
            continue;
        }
        if (d.pawn != p) { d = Down{}; d.pawn = p; }
        if (d.sinceMs <= 0) {
            std::string why;
            if (!HostCantHelp(why)) continue;
            d.sinceMs = now;
            if (m_logs++ < 200) Log(who + eb.NameWithNumber(p) + " is down and the host can't help (" + why + "): up by itself in 15 s");
        }
        if (now - d.sinceMs < kUpMs || now - d.askedMs < kRetryMs) continue;
        d.askedMs = now;
        const bool took = su->raise(p);
        if (++d.asks <= 5) Log(who + eb.NameWithNumber(p) + " asked to get up after 15 s: " + (took ? "accepted" : "refused, again in 2 s"));
    }
}

bool PortSelfUp::SomebodyUpBefore(double deadlineMs) const {
    for (const Down& d : m_down)
        if (d.pawn && d.sinceMs > 0 && d.asks < 5 && (deadlineMs <= 0 || d.sinceMs + kUpMs < deadlineMs)) return true;
    return false;
}

void PortSelfUp::ClientTick(double now) {
    if (!PortSquad::Get().MyDownSeen()) { m_mySinceMs = 0; m_hostSaid = false; return; }
    std::string why;
    if (m_mySinceMs > 0 || !HostCantHelp(why)) return;
    m_mySinceMs = now;
    GameState::Get().SetStatus("You are down and " + why + ": you get up by yourself in 15 seconds.");
    Log("PortSelfUp: we are down and " + why + ": up by ourselves in 15 s");
}

void PortSelfUp::FillSnapshot(GameSnapshot& s) const {
    s.selfUpSeconds = m_mySinceMs > 0 && EngineBridge::NowMs() - m_mySinceMs < kUpMs + kShowMs ? static_cast<float>(std::max(0.0, (m_mySinceMs + kUpMs - EngineBridge::NowMs()) / 1000.0)) : -1.0f;
}

} // namespace ME3Coop
