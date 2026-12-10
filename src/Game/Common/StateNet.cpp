#include "StateNet.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_map>
#include <vector>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Network/PacketDefs.hpp"
#include "Util/Validation.hpp"
#include "EngineBridge.hpp"
#include "LevelData.hpp"

// v0.21.23 (automation plan item 1, DECISIONS 054549c3): see StateNet.hpp. Built like OpNet (same world gating, warm-up and
// peer bookkeeping), but values instead of run counts: the newest value of each (name, field) on each screen, compared once a
// second; a difference must last kPersistMs before it is logged, and logs again only after it cleared.

namespace ME3Coop {
namespace StateNet {
namespace {
constexpr double kDigestMs = 1000.0;
constexpr double kCompareMs = 1000.0;
constexpr double kResendMs = 4000.0;          // an unchanged value goes out again at least this often (the peer drops it at kStaleMs)
constexpr double kWarmupMs = 15000.0;         // after the later of the two world starts (loads, spawns and streaming settle)
constexpr double kSummaryMs = 120000.0;
constexpr int kMaxDigestsPerSend = 4;         // at most 4 x 48 values a second per peer direction
constexpr int kMaxLinesPerWorld = 300;

uint64_t KeyOf(uint32_t key, uint8_t field) { return (static_cast<uint64_t>(key) << 8) | field; }
uint32_t KeyPart(uint64_t kf) { return static_cast<uint32_t>(kf >> 8); }
uint8_t FieldPart(uint64_t kf) { return static_cast<uint8_t>(kf & 0xFF); }

uint32_t HashName(const std::string& name) {
    std::string low = name;
    for (auto& c : low) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return Fnv1a32(low.c_str());
}

struct Val {
    int32_t v[3] = {0, 0, 0};
    double ms = 0;            // ours: last reported; theirs: last received
    double sentMs = -1e18;    // ours: last sent
    bool changed = true;      // ours: changed since last sent
};
struct Diff {
    double sinceMs = 0;
    bool logged = false;
    int32_t mine[3] = {0, 0, 0}, theirs[3] = {0, 0, 0};
    bool mineMissing = false, theirsMissing = false;
};
struct Peer {
    bool known = false;
    uint32_t mapHash = 0, worldSeq = 0;
    double compareFromMs = 0;
    double summaryMs = 0;
    std::unordered_map<uint64_t, Val> theirs;
    std::unordered_map<uint64_t, Diff> diffs;
    std::unordered_map<uint64_t, Val> modes;   // v0.21.26: Field::Mode values, kept across worlds (StuckWatch)
    uint32_t diverged = 0, converged = 0;
    void ResetView() { theirs.clear(); diffs.clear(); diverged = converged = 0; }
    void StartFrom(double ms) { compareFromMs = std::max(compareFromMs, ms); }
};
struct Fake { std::string name; Field field = Field::Custom; int32_t v[3] = {0, 0, 0}; double untilMs = 0; };   // v0.21.25
struct State {
    bool on = true;
    std::vector<Fake> fakes;
    uint64_t epoch = ~0ull;
    uint32_t worldSeq = 0, mapHash = 0;
    std::string map;
    bool settled = false;
    bool startPending = false;
    std::unordered_map<uint64_t, Val> own;
    std::unordered_map<uint32_t, std::string> names;   // key -> the name our provider used (for log lines)
    std::unordered_map<uint64_t, std::string> texts;   // ReportText's strings
    Peer peers[kMaxPlayers];
    double nextDigestMs = 0, nextCompareMs = 0;
    int lines = 0;
    uint64_t reports = 0;
};
State& St() { static State s; return s; }

bool InSession() {
    NetManager& net = NetManager::Get();
    return St().on && net.IsActive() && (net.IsHost() || net.IsHandshaken() || net.IsSimulated());
}

std::string PeerLabel(int idx) {
    NetManager& net = NetManager::Get();
    const int client = net.IsHost() ? idx : static_cast<int>(net.MySlot());
    return "Player " + std::to_string(client + 1);
}

std::string NameOf(uint32_t key) {
    auto it = St().names.find(key);
    if (it != St().names.end()) return it->second;
    char b[16];
    snprintf(b, sizeof(b), "#%08x", key);
    return b;
}

bool Fresh(const Val& v, double now) { return now - v.ms < kStaleMs; }

bool Differs(uint8_t field, const int32_t* a, const int32_t* b) {
    switch (static_cast<Field>(field)) {
    case Field::Location: {
        const double dx = double(a[0]) - b[0], dy = double(a[1]) - b[1], dz = double(a[2]) - b[2];
        return dx * dx + dy * dy + dz * dz > double(kLocationTolerance) * kLocationTolerance;
    }
    case Field::Health:
        return std::abs(a[0] - b[0]) > kHealthTolerance ||
               ((a[1] >= 0 && b[1] >= 0) && std::abs(a[1] - b[1]) > kHealthTolerance);
    default:
        return a[0] != b[0] || a[1] != b[1] || a[2] != b[2];
    }
}

std::string Hex(int32_t v) {
    char b[16];
    snprintf(b, sizeof(b), "#%08x", static_cast<uint32_t>(v));
    return b;
}

// One side's value as the log line shows it; text = our own string for hashed fields when it's ours
std::string Show(uint64_t kf, const int32_t* v, bool missing, bool ours) {
    if (missing) return "missing";
    const uint8_t field = FieldPart(kf);
    switch (static_cast<Field>(field)) {
    case Field::Present: case Field::Hidden: case Field::Crouch:
        return std::to_string(v[0]);
    case Field::Location:
        return "(" + std::to_string(v[0]) + "," + std::to_string(v[1]) + "," + std::to_string(v[2]) + ")";
    case Field::Health:
        return std::to_string(v[0]) + (v[1] >= 0 ? "/" + std::to_string(v[1]) : std::string());
    case Field::Anim:   // ME1 v0.21.185 (me1-qa 002219: 'DIVERGE player2 anim host=#00000001 client=#00000001'): ME1 reports three numbers
        return "tree " + std::to_string(v[0]) + ", matinee " + std::to_string(v[1]) + ", action " + std::to_string(v[2]);
    case Field::Weapon: case Field::Text: {
        if (ours) { auto it = St().texts.find(kf); if (it != St().texts.end()) return "'" + it->second + "'"; }
        return v[0] ? Hex(v[0]) : std::string("none");
    }
    case Field::Vehicle:
        if (ours) { auto it = St().texts.find(kf); if (it != St().texts.end()) return "'" + it->second + "'/" + std::to_string(v[1]); }
        return (v[0] ? Hex(v[0]) : std::string("none")) + "/" + std::to_string(v[1]);
    default:
        return std::to_string(v[0]) + "," + std::to_string(v[1]) + "," + std::to_string(v[2]);
    }
}

std::string DiffText(uint64_t kf, const Diff& d) {
    const bool host = NetManager::Get().IsHost();
    const std::string me = Show(kf, d.mine, d.mineMissing, true), them = Show(kf, d.theirs, d.theirsMissing, false);
    std::string extra;
    if (FieldPart(kf) == static_cast<uint8_t>(Field::Location) && !d.mineMissing && !d.theirsMissing) {
        const double dx = double(d.mine[0]) - d.theirs[0], dy = double(d.mine[1]) - d.theirs[1], dz = double(d.mine[2]) - d.theirs[2];
        extra = " " + std::to_string(static_cast<int>(std::sqrt(dx * dx + dy * dy + dz * dz))) + " apart";
    }
    return NameOf(KeyPart(kf)) + " " + FieldName(static_cast<Field>(FieldPart(kf))) + " host=" + (host ? me : them) +
           " client=" + (host ? them : me) + extra;
}

void LogLine(const std::string& line) {
    State& s = St();
    if (s.lines == kMaxLinesPerWorld) Log("StateNet: " + std::to_string(kMaxLinesPerWorld) + " lines in this world; quiet until the next one");
    if (s.lines++ >= kMaxLinesPerWorld) return;
    Log("StateNet: " + line);
}

void Summary(int idx, const char* why) {
    State& s = St();
    Peer& p = s.peers[idx];
    if (!p.known) return;
    int open = 0, logged = 0;
    for (auto& kv : p.diffs) { ++open; if (kv.second.logged) ++logged; }
    Log("StateNet: summary with " + PeerLabel(idx) + " (" + why + ", " + s.map + "): " + std::to_string(s.own.size()) + " values here, " +
        std::to_string(p.theirs.size()) + " from them; " + std::to_string(p.diverged) + " DIVERGE, " + std::to_string(p.converged) +
        " CONVERGE; " + std::to_string(open) + " differ now (" + std::to_string(logged) + " logged)");
}

void EnsureWorld() {
    State& s = St();
    EngineBridge& eb = EngineBridge::Get();
    const std::string map = LevelData::Lower(eb.MapName());
    if (eb.WorldEpoch() == s.epoch && map == s.map) {
        if (!s.settled && eb.WorldSettled()) {
            s.settled = true;
            s.startPending = true;
            for (Peer& p : s.peers) { p.ResetView(); p.StartFrom(EngineBridge::NowMs() + kWarmupMs); }
        }
        return;
    }
    for (int i = 0; i < kMaxPlayers; ++i) if (s.settled) Summary(i, "world ended");
    s.epoch = eb.WorldEpoch();
    s.map = map;
    s.mapHash = Fnv1a32(map.c_str());
    ++s.worldSeq;
    s.settled = false;
    s.startPending = false;
    s.own.clear();
    s.names.clear();
    s.texts.clear();
    s.lines = 0;
    for (Peer& p : s.peers) { p.ResetView(); p.compareFromMs = 0; }
}

void SendDigests(double now) {
    State& s = St();
    NetManager& net = NetManager::Get();
    std::vector<StateNetEntry> entries;
    for (auto& kv : s.own) {
        Val& v = kv.second;
        if (!Fresh(v, now)) continue;
        if (!v.changed && now - v.sentMs < kResendMs) continue;
        if (entries.size() >= static_cast<size_t>(kStateNetMaxEntries * kMaxDigestsPerSend)) break;   // the rest next second
        StateNetEntry e{};
        e.key = KeyPart(kv.first);
        e.field = FieldPart(kv.first);
        memcpy(e.v, v.v, sizeof(e.v));
        entries.push_back(e);
        v.sentMs = now;
        v.changed = false;
    }
    if (entries.empty() && !s.startPending) return;
    size_t at = 0;
    do {
        const size_t n = std::min(entries.size() - at, static_cast<size_t>(kStateNetMaxEntries));
        StateNetDigestHeader h{};
        h.count = static_cast<uint8_t>(n);
        h.flags = s.startPending ? kStateNetWorldStart : 0;
        h.mapHash = s.mapHash;
        h.worldSeq = s.worldSeq;
        std::vector<uint8_t> buf(sizeof(h) + n * sizeof(StateNetEntry));
        memcpy(buf.data(), &h, sizeof(h));
        if (n) memcpy(buf.data() + sizeof(h), entries.data() + at, n * sizeof(StateNetEntry));
        if (net.IsHost()) net.BroadcastRaw(CH_WORLD, buf.data(), buf.size(), true);
        else net.SendRawToSlot(kSlotHost, CH_WORLD, buf.data(), buf.size(), true);
        s.startPending = false;
        at += n;
    } while (at < entries.size());
}

void Compare(int idx, double now) {
    State& s = St();
    Peer& p = s.peers[idx];
    if (now < p.compareFromMs) return;
    // drop the peer's stale values
    for (auto it = p.theirs.begin(); it != p.theirs.end();) it = Fresh(it->second, now) ? std::next(it) : p.theirs.erase(it);
    std::vector<uint64_t> seen;
    auto check = [&](uint64_t kf, const Val* mine, const Val* theirs) {
        const bool present = FieldPart(kf) == static_cast<uint8_t>(Field::Present);
        const bool mineOk = mine && Fresh(*mine, now), theirsOk = theirs != nullptr;
        bool differs = false;
        if (mineOk && theirsOk) differs = Differs(FieldPart(kf), mine->v, theirs->v);
        // v0.21.47 (me3-qa 002075: "DIVERGE squad.1 present host=missing client=1" on the host and "host=1 client=missing" on the
        // client together, 15 s after a claim, CONVERGE ~10 s later): a value we stop reporting reads stale here kStaleMs after its
        // last report, but our digests resent it until then and the peer keeps each copy kStaleMs after receiving it, so the
        // peer's copy of the same report outlives ours by up to kStaleMs on both screens. Our own Present that went stale (kept
        // in s.own until 2 x kStaleMs) is leaving, not missing: no difference until it is gone; a real one shows after that.
        else if (present && !mineOk && mine && theirsOk) differs = false;
        else if (present && (mineOk || theirsOk)) differs = (mineOk ? mine->v[0] : theirs->v[0]) != 0;   // exists on one screen only
        auto d = p.diffs.find(kf);
        if (!differs) {
            if (d != p.diffs.end()) {
                if (d->second.logged) {
                    ++p.converged;
                    char secs[32];
                    snprintf(secs, sizeof(secs), "%.1f", (now - d->second.sinceMs) / 1000.0);
                    LogLine("CONVERGE " + NameOf(KeyPart(kf)) + " " + FieldName(static_cast<Field>(FieldPart(kf))) + " after " + secs + " s (" +
                            PeerLabel(idx) + ")" + ((mineOk && theirsOk) || present ? "" : " (no longer reported)"));
                }
                p.diffs.erase(d);
            }
            return;
        }
        if (d == p.diffs.end()) { d = p.diffs.emplace(kf, Diff{}).first; d->second.sinceMs = now; }
        Diff& df = d->second;
        df.mineMissing = !mineOk;
        df.theirsMissing = !theirsOk;
        if (mineOk) memcpy(df.mine, mine->v, sizeof(df.mine));
        if (theirsOk) memcpy(df.theirs, theirs->v, sizeof(df.theirs));
        if (!df.logged && now - df.sinceMs >= kPersistMs) {
            df.logged = true;
            ++p.diverged;
            LogLine("DIVERGE " + DiffText(kf, df) + " (" + PeerLabel(idx) + ")");
        }
    };
    for (auto& kv : p.theirs) {
        auto mine = s.own.find(kv.first);
        check(kv.first, mine == s.own.end() ? nullptr : &mine->second, &kv.second);
    }
    for (auto& kv : s.own)   // ours only: Present the peer doesn't report
        if (FieldPart(kv.first) == static_cast<uint8_t>(Field::Present) && !p.theirs.count(kv.first)) check(kv.first, &kv.second, nullptr);
    // differences whose values both went away
    for (auto it = p.diffs.begin(); it != p.diffs.end();) {
        auto mine = s.own.find(it->first);
        const bool any = p.theirs.count(it->first) || (mine != s.own.end() && Fresh(mine->second, now));
        if (!any) {
            if (it->second.logged) {
                ++p.converged;
                char secs[32];   // v0.21.26 (001902): the time here too
                snprintf(secs, sizeof(secs), "%.1f", (now - it->second.sinceMs) / 1000.0);
                LogLine("CONVERGE " + NameOf(KeyPart(it->first)) + " " + FieldName(static_cast<Field>(FieldPart(it->first))) + " after " + secs +
                        " s (no longer reported, " + PeerLabel(idx) + ")");
            }
            it = p.diffs.erase(it);
        } else ++it;
    }
}

void OnDigest(uint8_t slot, const uint8_t* d, size_t n) {
    NetManager& net = NetManager::Get();
    if (n < sizeof(StateNetDigestHeader)) return;
    StateNetDigestHeader h;
    memcpy(&h, d, sizeof(h));
    if (h.count > kStateNetMaxEntries || n != sizeof(h) + h.count * sizeof(StateNetEntry)) return;
    const int idx = net.IsHost() ? slot : 0;
    if (idx < 0 || idx >= kMaxPlayers || (net.IsHost() && slot == kSlotHost)) return;
    State& s = St();
    if (!s.on) return;
    EnsureWorld();
    Peer& p = s.peers[idx];
    const double now = EngineBridge::NowMs();
    if (!p.known || p.mapHash != h.mapHash || p.worldSeq != h.worldSeq || (h.flags & kStateNetWorldStart)) {
        p.known = true;
        p.mapHash = h.mapHash;
        p.worldSeq = h.worldSeq;
        p.ResetView();
        p.summaryMs = now + kSummaryMs;
        p.StartFrom(now + kWarmupMs);
    }
    for (int i = 0; i < h.count; ++i) {   // v0.21.26: modes whatever the worlds
        StateNetEntry e;
        memcpy(&e, d + sizeof(h) + static_cast<size_t>(i) * sizeof(StateNetEntry), sizeof(e));
        if (e.field != static_cast<uint8_t>(Field::Mode)) continue;
        Val& v = p.modes[KeyOf(e.key, e.field)];
        memcpy(v.v, e.v, sizeof(v.v));
        v.ms = now;
    }
    if (h.mapHash != s.mapHash || !s.settled) return;    // not the same world (yet)
    for (int i = 0; i < h.count; ++i) {
        StateNetEntry e;
        memcpy(&e, d + sizeof(h) + static_cast<size_t>(i) * sizeof(StateNetEntry), sizeof(e));
        if (!e.field) continue;
        Val& v = p.theirs[KeyOf(e.key, e.field)];
        memcpy(v.v, e.v, sizeof(v.v));
        v.ms = now;
    }
}

void Put(const std::string& name, Field f, int32_t a, int32_t b, int32_t c) {
    State& s = St();
    if (!s.on || name.empty()) return;
    EnsureWorld();
    const uint32_t key = HashName(name);
    s.names.emplace(key, name);
    Val& v = s.own[KeyOf(key, static_cast<uint8_t>(f))];
    if (v.v[0] != a || v.v[1] != b || v.v[2] != c) v.changed = true;
    v.v[0] = a; v.v[1] = b; v.v[2] = c;
    v.ms = EngineBridge::NowMs();
    ++s.reports;
}
} // namespace

const char* FieldName(Field f) {
    switch (f) {
    case Field::Present: return "present";
    case Field::Hidden: return "hidden";
    case Field::Location: return "location";
    case Field::Health: return "health";
    case Field::Cover: return "cover";
    case Field::Crouch: return "crouch";
    case Field::Weapon: return "weapon";
    case Field::Anim: return "anim";
    case Field::Vehicle: return "vehicle";
    case Field::Loot: return "loot";
    case Field::Plot: return "plot";
    case Field::Text: return "text";
    case Field::Mode: return "mode";
    case Field::Custom: return "custom";
    }
    return "field?";
}

void Initialize() {
    NetManager::Get().RegisterHandler(PacketType::StateDigest, [](uint8_t slot, const uint8_t* d, size_t n) { OnDigest(slot, d, n); });
}

void Report(const std::string& name, Field f, int32_t a, int32_t b, int32_t c) { Put(name, f, a, b, c); }

void ReportLocation(const std::string& name, float x, float y, float z) {
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)) return;
    Put(name, Field::Location, static_cast<int32_t>(std::lround(x)), static_cast<int32_t>(std::lround(y)), static_cast<int32_t>(std::lround(z)));
}

void ReportText(const std::string& name, Field f, const std::string& text) {
    State& s = St();
    if (!s.on || name.empty()) return;
    const uint32_t h = text.empty() ? 0u : HashName(text);
    Put(name, f, static_cast<int32_t>(h), 0, 0);
    s.texts[KeyOf(HashName(name), static_cast<uint8_t>(f))] = text;
}

bool PeerValue(int peer, const std::string& name, Field f, int32_t out[3]) {
    if (peer < 0 || peer >= kMaxPlayers) return false;
    Peer& p = St().peers[peer];
    auto& from = f == Field::Mode ? p.modes : p.theirs;   // v0.21.26
    auto it = from.find(KeyOf(HashName(name), static_cast<uint8_t>(f)));
    if (it == from.end() || !Fresh(it->second, EngineBridge::NowMs())) return false;
    memcpy(out, it->second.v, sizeof(it->second.v));
    return true;
}

bool OwnValue(const std::string& name, Field f, int32_t out[3]) {
    State& s = St();
    auto it = s.own.find(KeyOf(HashName(name), static_cast<uint8_t>(f)));
    if (it == s.own.end() || !Fresh(it->second, EngineBridge::NowMs())) return false;
    memcpy(out, it->second.v, sizeof(it->second.v));
    return true;
}

void Tick() {
    State& s = St();
    if (!s.on) return;
    EngineBridge& eb = EngineBridge::Get();
    EnsureWorld();
    NetManager& net = NetManager::Get();
    const double now = EngineBridge::NowMs();
    for (int i = 0; i < kMaxPlayers; ++i) {
        Peer& p = s.peers[i];
        if (!p.known) continue;
        const bool there = net.IsHost() ? (i != kSlotHost && net.IsSlotReady(static_cast<uint8_t>(i))) : (i == 0 && (net.IsHandshaken() || net.IsSimulated()));
        if (!there) { Summary(i, "player left"); p = Peer(); }
    }
    // v0.21.25: `statenet fake` values, reported here only
    for (auto it = s.fakes.begin(); it != s.fakes.end();) {
        if (now >= it->untilMs) { Log("StateNet: fake " + it->name + " " + FieldName(it->field) + " ended"); it = s.fakes.erase(it); continue; }
        Put(it->name, it->field, it->v[0], it->v[1], it->v[2]);
        ++it;
    }
    // our own stale values go (an actor no longer reported: Present then reads "missing" here)
    for (auto it = s.own.begin(); it != s.own.end();) it = now - it->second.ms > kStaleMs * 2 ? s.own.erase(it) : std::next(it);
    if (InSession() && (!eb.InGame() || !s.settled) && now >= s.nextDigestMs) {   // v0.21.26: our modes while we load
        s.nextDigestMs = now + kDigestMs;
        std::vector<StateNetEntry> modes;
        for (auto& kv : s.own) {
            if (FieldPart(kv.first) != static_cast<uint8_t>(Field::Mode) || !Fresh(kv.second, now) || modes.size() >= static_cast<size_t>(kStateNetMaxEntries)) continue;
            StateNetEntry e{};
            e.key = KeyPart(kv.first);
            e.field = FieldPart(kv.first);
            memcpy(e.v, kv.second.v, sizeof(e.v));
            modes.push_back(e);
        }
        if (!modes.empty() && (!net.IsHost() || net.ConnectedClientCount() > 0)) {
            StateNetDigestHeader h{};
            h.count = static_cast<uint8_t>(modes.size());
            h.mapHash = s.mapHash;
            h.worldSeq = s.worldSeq;
            std::vector<uint8_t> buf(sizeof(h) + modes.size() * sizeof(StateNetEntry));
            memcpy(buf.data(), &h, sizeof(h));
            memcpy(buf.data() + sizeof(h), modes.data(), modes.size() * sizeof(StateNetEntry));
            if (net.IsHost()) net.BroadcastRaw(CH_WORLD, buf.data(), buf.size(), true);
            else net.SendRawToSlot(kSlotHost, CH_WORLD, buf.data(), buf.size(), true);
        }
    }
    if (!InSession() || !eb.InGame() || !s.settled) return;
    if (now >= s.nextDigestMs) {
        s.nextDigestMs = now + kDigestMs;
        if (!net.IsHost() || net.ConnectedClientCount() > 0) SendDigests(now);
        else s.startPending = true;
    }
    if (now >= s.nextCompareMs) {
        s.nextCompareMs = now + kCompareMs;
        for (int i = 0; i < kMaxPlayers; ++i) {
            Peer& p = s.peers[i];
            if (!p.known || p.mapHash != s.mapHash) continue;
            Compare(i, now);
            if (now >= p.summaryMs) { p.summaryMs = now + kSummaryMs; Summary(i, "every 2 min"); }
        }
    }
}

std::string Probe(const std::string& args) {
    State& s = St();
    std::string a = args;
    while (!a.empty() && a.front() == ' ') a.erase(a.begin());
    std::string reply;
    const double now = EngineBridge::NowMs();
    if (a == "on" || a == "off") {
        s.on = a == "on";
        reply = std::string("state net ") + (s.on ? "on" : "off");
    } else if (a.rfind("dump", 0) == 0) {
        const std::string filter = LevelData::Lower(a.size() > 5 ? a.substr(5) : std::string());
        int shown = 0, matched = 0;
        for (auto& kv : s.own) {
            const std::string nm = NameOf(KeyPart(kv.first));
            if (!filter.empty() && LevelData::Lower(nm).find(filter) == std::string::npos) continue;
            ++matched;
            if (shown++ >= 80) continue;
            std::string line = "StateNet: dump " + nm + " " + FieldName(static_cast<Field>(FieldPart(kv.first))) + " here=" +
                               Show(kv.first, kv.second.v, !Fresh(kv.second, now), true);
            for (int i = 0; i < kMaxPlayers; ++i) {
                auto t = s.peers[i].theirs.find(kv.first);
                if (s.peers[i].known && t != s.peers[i].theirs.end())
                    line += " " + (NetManager::Get().IsHost() ? PeerLabel(i) : std::string("host")) + "=" + Show(kv.first, t->second.v, false, false);
            }
            Log(line);
        }
        reply = "dump: " + std::to_string(matched) + " values match (80 shown)";
    } else if (a.rfind("fake", 0) == 0) {   // v0.21.25: fake <name> <field> <a> [<b> [<c>]] [for <s>] | fake off
        std::vector<std::string> w;
        for (size_t i = 4, j; i < a.size(); i = j) {
            while (i < a.size() && a[i] == ' ') ++i;
            j = a.find(' ', i);
            if (j == std::string::npos) j = a.size();
            if (j > i) w.push_back(a.substr(i, j - i));
        }
        if (w.size() == 1 && w[0] == "off") { reply = std::to_string(s.fakes.size()) + " fakes ended"; s.fakes.clear(); }
        else {
            Fake f;
            double secs = 30;
            int field = 0;
            if (w.size() >= 2) for (int k = 1; k <= 14; ++k) if (LevelData::Lower(w[1]) == FieldName(static_cast<Field>(k))) field = k;
            size_t vals = 0;
            for (size_t k = 2; k < w.size(); ++k) {
                if (w[k] == "for" && k + 1 < w.size()) { secs = atof(w[k + 1].c_str()); break; }
                if (vals < 3) f.v[vals++] = static_cast<int32_t>(atol(w[k].c_str()));
            }
            if (w.size() < 3 || !field || !vals || secs < 1 || secs > 600) reply = "usage: statenet fake <name> <field> <a> [<b> [<c>]] [for <seconds 1-600>] | fake off";
            else {
                f.name = w[0];
                f.field = static_cast<Field>(field);
                f.untilMs = now + secs * 1000.0;
                s.fakes.push_back(f);
                reply = "fake " + f.name + " " + FieldName(f.field) + " = " + std::to_string(f.v[0]) + "," + std::to_string(f.v[1]) + "," +
                        std::to_string(f.v[2]) + " here only for " + std::to_string(static_cast<int>(secs)) + " s";
            }
        }
    } else if (a == "diverge") {
        int n = 0;
        for (int i = 0; i < kMaxPlayers; ++i)
            for (auto& kv : s.peers[i].diffs) {
                char secs[32];
                snprintf(secs, sizeof(secs), "%.1f", (now - kv.second.sinceMs) / 1000.0);
                Log("StateNet: differs " + DiffText(kv.first, kv.second) + " for " + secs + " s (" + PeerLabel(i) + ")" + (kv.second.logged ? "" : " (not yet logged)"));
                ++n;
            }
        reply = std::to_string(n) + " differences now";
    } else {
        int peers = 0;
        for (Peer& p : s.peers) if (p.known) ++peers;
        reply = std::string("state net ") + (s.on ? "on" : "off") + (InSession() ? ", in a session" : ", no session") + "; world " +
                std::to_string(s.worldSeq) + " " + s.map + (s.settled ? " settled" : " not settled") + "; " + std::to_string(s.own.size()) +
                " values here (" + std::to_string(s.reports) + " reports); " + std::to_string(peers) + " peers; " + std::to_string(s.lines) + " lines";
    }
    Log("StateNet: probe: " + reply);
    return reply;
}

} // namespace StateNet
} // namespace ME3Coop
