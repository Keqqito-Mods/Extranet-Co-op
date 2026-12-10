#include "PortOpResult.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Util/Validation.hpp"
#include "GameState.hpp"
#include "LevelData.hpp"

namespace ME3Coop {

using namespace Sdk;

namespace PortHooks {   // the detours' hot path (PortHooks.hpp)
bool OpResultActivating(UObject* op) { return PortOpResult::Get().OnActivating(op); }
void OpResultActivated(UObject* op) { PortOpResult::Get().OnActivated(op); }
}

namespace {
constexpr double kKeepMs = 10000.0;     // a host result older than this is dropped (our chain didn't come)
constexpr size_t kQueue = 16;           // per op
// ME3 v0.18.93 (QA 000929): a host result that comes this soon after a run of ours that had none belongs to that run; dropped
constexpr double kOwnRunPairMs = 4000.0;
// FSeqOpOutputLink flags (Engine_structs.h, LE1 and LE2 alike: bHasImpulse 0x1, bDisabled 0x2 of the dword at 0x34)
constexpr uint32_t kOutImpulse = SeqOutputLink_bHasImpulse;
constexpr uint32_t kOutDisabled = 0x00000002;
static_assert(kOutImpulse == 0x1 && SeqOutputLink_Flags == 0x34, "FSeqOpOutputLink flags (LE1/LE2)");

bool Active(bool host) {
    NetManager& net = NetManager::Get();
    EngineBridge& eb = EngineBridge::Get();
    if (!net.IsActive() || !eb.InMission() || !GameState::Get().Settings().kismetSync.load()) return false;
    return host ? (net.IsHost() && net.ConnectedClientCount() > 0) : net.IsClient();
}
}

PortOpResult& PortOpResult::Get() {
    static PortOpResult instance;
    return instance;
}

void PortOpResult::Initialize() {
    NetManager::Get().RegisterHandler(PacketType::KismetOpResult, [this](uint8_t, const uint8_t* d, size_t) {
        if (!NetManager::Get().IsClient()) return;
        KismetOpResultPacket p;
        memcpy(&p, d, sizeof(p));
        p.path[sizeof(p.path) - 1] = 0;
        OnResult(p);
    });
}

void PortOpResult::OnSessionEnded() {
    m_results.clear();
    m_ownRuns.clear();
    m_restore.clear();
}

int PortOpResult::KindOf(UObject* op) {
    EngineBridge& eb = EngineBridge::Get();
    if (!op) return 0;
    const int kind = eb.IsA(op, "BioSeqAct_SwitchWeighted") ? 1 : eb.IsA(op, "SeqAct_RandomSwitch") ? 2 : 0;
    if (!kind) return 0;
    return LevelData::PolicyOf(eb.ClassOf(op)) == LevelData::Policy::SendResult ? kind : 0;
}

void PortOpResult::Tick() {
    EngineBridge& eb = EngineBridge::Get();
    if (eb.WorldEpoch() != m_epoch) {
        m_epoch = eb.WorldEpoch();
        m_results.clear();
        m_ownRuns.clear();
        m_restore.clear();   // their ops went with the old world
    }
    if (m_restore.empty()) return;
    for (const Restore& r : m_restore) {
        if (r.epoch != eb.WorldEpoch() || !eb.IsLiveObject(r.op) || !eb.IsA(r.op, "SeqAct_RandomSwitch")) continue;
        auto& outs = Field<TArray<uint8_t>>(r.op, SeqOp_OutputLinks);
        for (int i : r.links)
            if (outs.Data && i < outs.Count)
                Field<uint32_t>(outs.Data + static_cast<size_t>(i) * SeqOutputLink_Stride, SeqOutputLink_Flags) &= ~kOutDisabled;
    }
    m_restore.clear();
}

void PortOpResult::OnResult(const KismetOpResultPacket& p) {
    if (!p.outputMask) return;
    const double now = EngineBridge::NowMs();
    auto own = m_ownRuns.find(p.pathHash);
    if (own != m_ownRuns.end()) {
        auto& runs = own->second;
        while (!runs.empty() && now - runs.front() > kOwnRunPairMs) runs.erase(runs.begin());
        if (!runs.empty()) {
            const double ahead = now - runs.front();
            runs.erase(runs.begin());
            if (runs.empty()) m_ownRuns.erase(own);
            if (m_recvLogs < 60) {
                ++m_recvLogs;
                char line[64];
                snprintf(line, sizeof(line), "%.2f s after our own run of it", ahead / 1000.0);
                Log(std::string("PortOpResult: the host's result for ") + SafeString(p.path) + " came " + line + "; it was that run's, dropped");
            }
            return;
        }
        m_ownRuns.erase(own);
    }
    auto& q = m_results[p.pathHash];
    while (!q.empty() && (q.size() >= kQueue || now - q.front().ms > kKeepMs)) q.erase(q.begin());
    q.push_back(HostResult{ p.outputMask, now });
    if (m_recvLogs < 30) {
        ++m_recvLogs;
        char mask[16];
        snprintf(mask, sizeof(mask), "0x%X", p.outputMask);
        Log(std::string("PortOpResult: the host's result for ") + SafeString(p.path) + ": outputs " + mask + " (kept 10 s for our copy)");
    }
}

void PortOpResult::OnActivated(UObject* op) {
    if (!op || !Active(true)) return;
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.IsOnGameThread()) return;
    const int kind = KindOf(op);
    if (!kind) return;
    auto& outs = Field<TArray<uint8_t>>(op, SeqOp_OutputLinks);
    const int n = outs.Data ? std::min(outs.Count, 32) : 0;
    uint32_t mask = 0;
    for (int i = 0; i < n; ++i)
        if (Field<uint32_t>(outs.Data + static_cast<size_t>(i) * SeqOutputLink_Stride, SeqOutputLink_Flags) & kOutImpulse) mask |= 1u << i;
    const std::string path = LevelData::NormalizeOpPath(eb.FullPath(op, 12));
    if (!mask) {
        // a RandomSwitch whose native pick comes after its script event shows nothing yet: logged so a run tells
        if (m_sendLogs < 40) { ++m_sendLogs; Log("PortOpResult: " + path + " (" + eb.Name(eb.ClassOf(op)) + ") ran here with no output set yet; nothing sent"); }
        return;
    }
    KismetOpResultPacket p{};
    CopyToField(p.path, path);
    p.pathHash = Fnv1a32(p.path);
    p.outputMask = mask;
    NetManager::Get().Broadcast(CH_WORLD, p, true);
    ++m_sent;
    if (m_sendLogs < 40) {
        ++m_sendLogs;
        char m[16];
        snprintf(m, sizeof(m), "0x%X", mask);
        Log("PortOpResult: told clients " + path + " (" + eb.Name(eb.ClassOf(op)) + ") fired outputs " + m + " (" + std::to_string(m_sent) + " results sent)");
    }
}

bool PortOpResult::OnActivating(UObject* op) {
    if (!op || !Active(false)) return true;
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.IsOnGameThread()) return true;
    const int kind = KindOf(op);
    if (!kind) return true;
    const double now = EngineBridge::NowMs();
    const std::string path = LevelData::NormalizeOpPath(eb.FullPath(op, 12));
    const uint32_t h = Fnv1a32(path.c_str());
    uint32_t mask = 0;
    auto it = m_results.find(h);
    if (it != m_results.end()) {
        auto& q = it->second;
        while (!q.empty() && now - q.front().ms > kKeepMs) q.erase(q.begin());
        if (!q.empty()) { mask = q.front().mask; q.erase(q.begin()); }
        if (q.empty()) m_results.erase(it);
    }
    const std::string cls = eb.Name(eb.ClassOf(op));
    if (!mask) {
        auto& runs = m_ownRuns[h];          // the host's result for this run may still come
        while (!runs.empty() && (runs.size() >= kQueue || now - runs.front() > kOwnRunPairMs)) runs.erase(runs.begin());
        runs.push_back(now);
        ++m_missed;
        if (m_missLogs < 30) { ++m_missLogs; Log("PortOpResult: our " + path + " (" + cls + ") ran with no host result here; it decides for itself (" + std::to_string(m_missed) + " so far)"); }
        return true;
    }
    auto& outs = Field<TArray<uint8_t>>(op, SeqOp_OutputLinks);
    const int n = outs.Data ? std::min(outs.Count, 32) : 0;
    if (n <= 0 || (n < 32 && (mask >> n))) {
        if (m_missLogs < 30) { ++m_missLogs; Log("PortOpResult: the host's outputs for " + path + " don't fit our copy's " + std::to_string(n) + " outputs; it decides for itself"); }
        return true;
    }
    auto flagsOf = [&](int i) -> uint32_t& { return Field<uint32_t>(outs.Data + static_cast<size_t>(i) * SeqOutputLink_Stride, SeqOutputLink_Flags); };
    ++m_taken;
    char m[16];
    snprintf(m, sizeof(m), "0x%X", mask);
    bool already = false;                   // RandomSwitch: did the native pick run before its event?
    for (int i = 0; i < n; ++i) if (flagsOf(i) & kOutImpulse) already = true;
    if (kind == 1 || already) {
        for (int i = 0; i < n; ++i) {
            if (mask & (1u << i)) flagsOf(i) |= kOutImpulse;
            else flagsOf(i) &= ~kOutImpulse;
        }
        if (m_takeLogs < 60) { ++m_takeLogs; Log("PortOpResult: our " + path + " (" + cls + ") takes the host's outputs " + m + (kind == 1 ? " (its script skipped)" : " (set over its own pick)")); }
        return kind != 1;
    }
    Restore r;
    r.op = op;
    r.epoch = eb.WorldEpoch();
    for (int i = 0; i < n; ++i) {
        uint32_t& f = flagsOf(i);
        if (!(mask & (1u << i)) && !(f & kOutDisabled)) { f |= kOutDisabled; r.links.push_back(i); }
    }
    if (!r.links.empty()) m_restore.push_back(r);
    if (m_takeLogs < 60) { ++m_takeLogs; Log("PortOpResult: our " + path + " (" + cls + ") picks the host's links " + m + " (" + std::to_string(r.links.size()) + " others off for this run)"); }
    return true;
}

} // namespace ME3Coop
