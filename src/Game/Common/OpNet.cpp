#include "OpNet.hpp"
#include "ClassScan.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Network/PacketDefs.hpp"
#include "Util/Validation.hpp"
#include "EngineBridge.hpp"
#include "LevelData.hpp"

namespace ME3Coop {
namespace OpNet {
namespace {
constexpr double kDigestMs = 2000.0;
constexpr double kCompareMs = 2000.0;
constexpr double kQuietMs = 8000.0;     // an op is compared once neither screen has run it for this long
constexpr double kSummaryMs = 60000.0;
constexpr int kMaxFlagsPerWorld = 200;
// v0.18.96 (ME2 QA 000940 via me2-code: a joiner's load-time ops were flagged on every join, the host's load having come before
// the joiner's world start): runs count for a peer only from 30 s after the later of the two world starts, on both sides.
constexpr double kWarmupMs = 30000.0;
constexpr double kIndexSliceMs = 1.5;       // v0.21.256: of one tick
constexpr double kIndexEveryMs = 60000.0;   // our world's SequenceOps indexed by hash at most this often (an op only the peer ran)

struct OpInfo { std::string path; std::string cls; LevelData::Policy policy = LevelData::Policy::Unknown; };

// v0.18.100 (ME1 QA 000992 via me1-code; ME3's Tutorial_Ambients in 000945/000950): ops inside an ambient sequence (a path segment
// with "ambient" in it: ME1's AmbientCharacters prefabs, ME3's Tutorial_Ambients) loop on each screen's own timing; their counts
// drift, so they are counted as local differences, never flagged
bool IsAmbientPath(const std::string& lowerPath) {
    // every segment but the last (the op's own name)
    for (size_t start = 0, dot; (dot = lowerPath.find('.', start)) != std::string::npos; start = dot + 1)
        if (lowerPath.substr(start, dot - start).find("ambient") != std::string::npos) return true;
    return false;
}
bool CountsAsLocal(const OpInfo& oi) { return oi.policy == LevelData::Policy::Local || IsAmbientPath(oi.path); }
struct Count { uint32_t runs = 0, skipped = 0; double lastMs = 0, firstMs = 0; };
struct Peer {
    bool known = false;
    uint32_t mapHash = 0, worldSeq = 0;
    std::unordered_map<uint32_t, Count> theirs;   // since the compare start
    std::unordered_map<uint32_t, Count> mine;     // ours since the compare start
    std::unordered_map<uint32_t, uint32_t> flagged;
    double summaryMs = 0;
    double compareFromMs = 0;        // v0.18.96: runs before this don't count (the warm-up after either world start)
    uint32_t flags = 0;
    // v0.18.97 (ME1 QA 000942 via me1-code: the host's load-time ops ran before the session, the client's inside its window, so
    // every one read "host 0, Player 2 1"): when the window opens each side sends the ops it ran before it (entries with runs 0);
    // a side with no run in the window that ran the op before it isn't counted as a difference
    std::unordered_set<uint32_t> ranBefore;   // the peer ran these before our window opened
    bool preSent = false;                     // our own list went to this peer
    void ResetView() { theirs.clear(); mine.clear(); flagged.clear(); ranBefore.clear(); preSent = false; flags = 0; }
    void StartFrom(double ms) { compareFromMs = std::max(compareFromMs, ms); }
};
struct State {
    bool on = true;
    uint64_t epoch = ~0ull;
    uint32_t worldSeq = 0, mapHash = 0;
    std::string map;
    bool settled = false;            // our world settled in this epoch: counting
    bool startPending = false;       // the next digest carries kOpNetWorldStart
    std::unordered_map<uint32_t, OpInfo> info;
    std::unordered_map<uint32_t, Count> pending;   // runs since our last digest
    std::unordered_map<uint32_t, Count> totals;    // this world, for `opnet dump`
    Peer peers[kMaxPlayers];
    double nextDigestMs = 0, nextCompareMs = 0;
    double indexedMs = -1e18;        // v0.18.96: when our world's ops were last indexed by hash
    int32_t indexCursor = -1;        // v0.21.256: the pass under way (GObjects index), -1 = none
    int indexAdded = 0, indexTicks = 0;
    std::unordered_map<UObject*, double> modRuns;   // v0.18.98: ops the mod activates again itself (ModRun)
    uint32_t modRunsSeen = 0;
    int flagLines = 0;
};
State& St() { static State s; return s; }

// v0.18.97 (ME1 QA 000942 with fe6172f in: the host loaded, then hosted, and had counted nothing before it hosted, so its load-time
// ops were missing from "ran before your window"): every screen counts whenever the op net is on, session or not; digests and
// comparisons need a session (InSession)
bool Counting() { return St().on; }

bool InSession() {
    NetManager& net = NetManager::Get();
    // v0.18.96 (000940 cause 1): a host counts from its own world start, clients or not (a host that loaded, then hosted, knew none
    // of its load-time ops); digests go out only with a client there
    return St().on && net.IsActive() && (net.IsHost() || net.IsHandshaken() || net.IsSimulated());   // sim: one-PC tests
}

// v0.18.96 (000940 cause 3: "? [policy unknown]" for every op only the peer ran, so its local ones were flagged here): our own
// world's SequenceOps by hash, for ops this screen never ran (class, policy, path); at most once a minute, on a miss.
// v0.21.256 (me2-qa 004230: 60 ms in one tick after a join, 40 ms a minute in a mission): a pass runs in slices of kIndexSliceMs a tick;
// Compare leaves an op we don't know alone until the pass is through, and looks again at its next turn.
void IndexWorldOps(double now) {
    State& s = St();
    if (s.indexCursor >= 0 || now - s.indexedMs < kIndexEveryMs) return;
    s.indexedMs = now;
    s.indexCursor = s.indexAdded = s.indexTicks = 0;
}

void IndexSlice() {
    State& s = St();
    if (s.indexCursor < 0) return;
    EngineBridge& eb = EngineBridge::Get();
    UClass* seqOp = eb.FindClass("SequenceOp");
    TArray<UObject*>* objs = eb.GObjects();
    if (!seqOp || !objs || !objs->Data) { s.indexCursor = -1; return; }
    ++s.indexTicks;
    const double start = EngineBridge::NowMs();
    int& added = s.indexAdded;
    // v0.21.255 (me2-qa 004217/004223: one tick of 82 to 93 ms after a join): the class test once per class, and each sequence's
    // normalized path once for all its ops (paths are normalized segment by segment, so the joined text is the same)
    ClassScan ops(seqOp);
    std::unordered_map<const UObject*, std::string> outers;   // this slice's: an outer can be freed between ticks
    for (; s.indexCursor < objs->Count; ++s.indexCursor) {
        if ((s.indexCursor & 63) == 63 && EngineBridge::NowMs() - start > kIndexSliceMs) return;   // goes on here next tick
        UObject* o = objs->Data[s.indexCursor];
        if (!o || !ops.Is(o)) continue;
        const UObject* outer = Field<UObject*>(o, Sdk::Object_Outer);
        std::string norm;
        if (outer && eb.IsLiveObject(outer)) {
            auto at = outers.find(outer);
            if (at == outers.end()) at = outers.emplace(outer, LevelData::NormalizeOpPath(eb.FullPath(outer, 11))).first;
            norm = at->second + "." + LevelData::NormalizeOpPath(eb.NameWithNumber(o));
        } else {
            norm = LevelData::NormalizeOpPath(eb.FullPath(o, 12));
        }
        const uint32_t h = Fnv1a32(norm.c_str());
        if (s.info.count(h)) continue;
        OpInfo oi;
        oi.path = LevelData::Lower(eb.FullPath(o, 12));
        UClass* cls = eb.ClassOf(o);
        oi.cls = cls ? eb.Name(cls) : "?";
        oi.policy = LevelData::PolicyOf(cls);
        s.info.emplace(h, std::move(oi));
        ++added;
    }
    s.indexCursor = -1;
    Log("OpNet: indexed this world's Kismet ops for ops only the other screen ran: " + std::to_string(added) + " added (over " + std::to_string(s.indexTicks) + " frames)");
}

std::string PeerName(int idx) {
    return NetManager::Get().IsHost() ? "Player " + std::to_string(idx + 1) : std::string("here");
}

std::string Note(const OpInfo* oi) {
    if (!oi) return std::string();
    std::string note;
    if (const LevelData::Gate* g = LevelData::GateTargeting(oi->path))
        note += " [first-time target of gate plot " + std::to_string(g->plotBool) + (g->clearedElsewhere ? ", cleared elsewhere" : "") + "]";
    const auto groups = LevelData::GroupsOf(oi->path);
    if (!groups.empty()) {
        note += " [matinee groups with several actors:";
        for (const LevelData::Group* g : groups) note += " " + g->group + "(" + std::to_string(g->actors.size()) + ")";
        note += "]";
    }
    return note;
}

void Summary(int idx, const char* why) {
    State& s = St();
    Peer& p = s.peers[idx];
    if (!p.known) return;
    std::unordered_set<uint32_t> all;
    for (auto& kv : p.mine) all.insert(kv.first);
    for (auto& kv : p.theirs) all.insert(kv.first);
    int local = 0;
    for (uint32_t h : all) {
        auto a = p.mine.find(h), b = p.theirs.find(h);
        const uint32_t ra = a == p.mine.end() ? 0 : a->second.runs, rb = b == p.theirs.end() ? 0 : b->second.runs;
        auto oi = s.info.find(h);
        if (ra != rb && oi != s.info.end() && CountsAsLocal(oi->second)) ++local;
    }
    Log("OpNet: summary " + s.map + " vs " + (NetManager::Get().IsHost() ? PeerName(idx) : std::string("the host")) + " (" + why + "): " +
        std::to_string(all.size()) + " ops seen, " + std::to_string(p.flags) + " flagged, " + std::to_string(local) +
        " local differences (only ops whose Activated reaches ProcessEvent are counted)");
}

void EnsureWorld() {
    State& s = St();
    EngineBridge& eb = EngineBridge::Get();
    const std::string map = LevelData::Lower(eb.MapName());
    if (eb.WorldEpoch() == s.epoch && map == s.map) {
        if (!s.settled && eb.WorldSettled()) {     // counting starts now; peers' views start again from here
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
    s.info.clear();
    s.pending.clear();
    s.totals.clear();
    s.flagLines = 0;
    s.indexedMs = -1e18;
    s.indexCursor = -1;
    for (Peer& p : s.peers) { p.ResetView(); p.compareFromMs = 0; }
}

void SendDigests(double now) {
    State& s = St();
    NetManager& net = NetManager::Get();
    if (s.pending.empty() && !s.startPending) return;
    std::vector<OpNetEntry> entries;
    entries.reserve(s.pending.size());
    for (auto& kv : s.pending) {
        OpNetEntry e{};
        e.pathHash = kv.first;
        e.runs = static_cast<uint16_t>(std::min<uint32_t>(kv.second.runs, 65535));
        e.skipped = static_cast<uint16_t>(std::min<uint32_t>(kv.second.skipped, e.runs));
        entries.push_back(e);
    }
    s.pending.clear();
    size_t at = 0;
    do {
        const size_t n = std::min(entries.size() - at, static_cast<size_t>(kOpNetMaxEntries));
        OpNetDigestHeader h{};
        h.count = static_cast<uint8_t>(n);
        h.flags = s.startPending ? kOpNetWorldStart : 0;
        h.mapHash = s.mapHash;
        h.worldSeq = s.worldSeq;
        std::vector<uint8_t> buf(sizeof(h) + n * sizeof(OpNetEntry));
        memcpy(buf.data(), &h, sizeof(h));
        if (n) memcpy(buf.data() + sizeof(h), entries.data() + at, n * sizeof(OpNetEntry));
        if (net.IsHost()) net.BroadcastRaw(CH_WORLD, buf.data(), buf.size(), true);
        else net.SendRawToSlot(kSlotHost, CH_WORLD, buf.data(), buf.size(), true);
        s.startPending = false;
        at += n;
    } while (at < entries.size());
    (void)now;
}

// v0.18.97: the ops we ran before this peer's window opened, as entries with runs 0 (to that peer only)
void SendRanBefore(int idx, double before) {
    State& s = St();
    NetManager& net = NetManager::Get();
    std::vector<OpNetEntry> entries;
    for (auto& kv : s.totals)
        if (kv.second.runs && kv.second.firstMs < before) { OpNetEntry e{}; e.pathHash = kv.first; entries.push_back(e); }
    for (size_t at = 0; at < entries.size();) {
        const size_t n = std::min(entries.size() - at, static_cast<size_t>(kOpNetMaxEntries));
        OpNetDigestHeader h{};
        h.count = static_cast<uint8_t>(n);
        h.mapHash = s.mapHash;
        h.worldSeq = s.worldSeq;
        std::vector<uint8_t> buf(sizeof(h) + n * sizeof(OpNetEntry));
        memcpy(buf.data(), &h, sizeof(h));
        memcpy(buf.data() + sizeof(h), entries.data() + at, n * sizeof(OpNetEntry));
        if (net.IsHost()) net.SendRawToSlot(static_cast<uint8_t>(idx), CH_WORLD, buf.data(), buf.size(), true);
        else net.SendRawToSlot(kSlotHost, CH_WORLD, buf.data(), buf.size(), true);
        at += n;
    }
    Log("OpNet: told " + (net.IsHost() ? PeerName(idx) : std::string("the host")) + " the " + std::to_string(entries.size()) +
        " ops we ran before its compare window (a side that ran one only before it is not a difference)");
}

void Compare(int idx, double now) {
    State& s = St();
    Peer& p = s.peers[idx];
    const bool host = NetManager::Get().IsHost();
    std::unordered_set<uint32_t> all;
    for (auto& kv : p.mine) all.insert(kv.first);
    for (auto& kv : p.theirs) all.insert(kv.first);
    for (uint32_t h : all) {
        Count a, b;
        if (auto it = p.mine.find(h); it != p.mine.end()) a = it->second;
        if (auto it = p.theirs.find(h); it != p.theirs.end()) b = it->second;
        if (now - std::max(a.lastMs, b.lastMs) < kQuietMs) continue;
        {   // v0.18.97: a side with no run in the window that ran it before the window opened (one run on each screen, at
            // different times) isn't a difference
            const bool peerBefore = p.ranBefore.count(h) > 0;
            auto t = s.totals.find(h);
            const bool meBefore = t != s.totals.end() && t->second.runs && t->second.firstMs < p.compareFromMs;
            if ((a.runs == 0 && meBefore) || (b.runs == 0 && peerBefore)) continue;
        }
        const Count& hostC = host ? a : b;
        const Count& cliC = host ? b : a;
        auto oi = s.info.find(h);
        if (oi == s.info.end()) { IndexWorldOps(now); if (s.indexCursor >= 0) continue; }   // v0.18.96: an op only the peer ran
        const OpInfo* info = oi == s.info.end() ? nullptr : &oi->second;
        const LevelData::Policy pol = info ? info->policy : LevelData::Policy::Unknown;
        uint32_t diff = 0;
        if (info && CountsAsLocal(*info)) continue;                            // counted in the summary (local, or ambient)
        // v0.18.96 (000940): a matinee that loops runs from when each screen started it; only "never ran there" counts
        if (info && info->cls == "SeqAct_Interp" && hostC.runs && cliC.runs) continue;
        if (pol == LevelData::Policy::HostOnly) diff = cliC.runs - std::min(cliC.runs, cliC.skipped);   // the client ran it for real
        else diff = hostC.runs > cliC.runs ? hostC.runs - cliC.runs : cliC.runs - hostC.runs;
        if (!diff || diff <= p.flagged[h]) continue;
        p.flagged[h] = diff;
        ++p.flags;
        if (s.flagLines >= kMaxFlagsPerWorld) continue;
        if (++s.flagLines == kMaxFlagsPerWorld) Log("OpNet: " + std::to_string(kMaxFlagsPerWorld) + " lines in this world; the rest only count in the summaries");
        char hash[16];
        snprintf(hash, sizeof(hash), "#%08x", h);
        const std::string who = host ? PeerName(idx) : std::string("here");
        // v0.18.95 (QA 000939 (d): host-only lines with equal counts read as a difference): a host-only class is flagged because
        // a client ran it with its script (our mod didn't skip it there), whatever the counts; the line says so.
        const std::string where = host ? who : std::string("here");
        const std::string what = pol == LevelData::Policy::HostOnly
            ? ": a host-only class ran on " + where + " " + std::to_string(cliC.runs - std::min(cliC.runs, cliC.skipped)) +
              " times with its script (the mod skipped " + std::to_string(cliC.skipped) + "); host " + std::to_string(hostC.runs)
            : ": host ran it " + std::to_string(hostC.runs) + " times, " + who + " " + std::to_string(cliC.runs) +
              (cliC.skipped ? " (" + std::to_string(cliC.skipped) + " skipped by the mod there)" : std::string()) +
              (!info ? " (not loaded on this screen; the other screen logs its path unless its class is local there)" : std::string());
        Log("OpNet: " + s.map + " " + (info ? info->cls : std::string("?")) + " " + (info ? info->path : std::string(hash)) +
            (info ? " (" + std::string(hash) + ")" : std::string()) + what + " [policy " + LevelData::PolicyName(pol) + "]" + Note(info));
    }
}

void OnDigest(uint8_t slot, const uint8_t* d, size_t n) {
    NetManager& net = NetManager::Get();
    if (n < sizeof(OpNetDigestHeader)) return;
    OpNetDigestHeader h;
    memcpy(&h, d, sizeof(h));
    if (h.count > kOpNetMaxEntries || n != sizeof(h) + h.count * sizeof(OpNetEntry)) return;
    const int idx = net.IsHost() ? slot : 0;
    if (idx < 0 || idx >= kMaxPlayers || (net.IsHost() && slot == kSlotHost)) return;
    State& s = St();
    if (!s.on) return;
    EnsureWorld();
    Peer& p = s.peers[idx];
    if (!p.known || p.mapHash != h.mapHash || p.worldSeq != h.worldSeq || (h.flags & kOpNetWorldStart)) {
        p.known = true;
        p.mapHash = h.mapHash;
        p.worldSeq = h.worldSeq;
        p.ResetView();
        p.summaryMs = EngineBridge::NowMs() + kSummaryMs;
        p.StartFrom(EngineBridge::NowMs() + kWarmupMs);
    }
    if (h.mapHash != s.mapHash || !s.settled) return;    // not the same world (yet): nothing to compare
    const double now = EngineBridge::NowMs();
    if (now < p.compareFromMs) return;                   // v0.18.96: the warm-up after a world start
    for (int i = 0; i < h.count; ++i) {
        OpNetEntry e;
        memcpy(&e, d + sizeof(h) + static_cast<size_t>(i) * sizeof(OpNetEntry), sizeof(e));
        if (!e.runs) { p.ranBefore.insert(e.pathHash); continue; }   // v0.18.97: "ran before your window"
        Count& c = p.theirs[e.pathHash];
        c.runs += e.runs;
        c.skipped += std::min(e.skipped, e.runs);
        c.lastMs = now;
    }
}
} // namespace

void Initialize() {
    NetManager::Get().RegisterHandler(PacketType::OpNetDigest, [](uint8_t slot, const uint8_t* d, size_t n) { OnDigest(slot, d, n); });
}

void ModRun(UObject* op) {
    if (!op) return;
    State& s = St();
    if (s.modRuns.size() > 256) s.modRuns.clear();
    s.modRuns[op] = EngineBridge::NowMs();
}

void Note(UObject* op, bool skippedHere) {
    if (!op || !Counting()) return;
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.IsOnGameThread()) return;
    EnsureWorld();
    State& s = St();
    if (auto m = s.modRuns.find(op); m != s.modRuns.end()) {   // v0.18.98: the mod's own activation, not the game's
        const bool ours = EngineBridge::NowMs() - m->second < 2000.0;
        s.modRuns.erase(m);
        if (ours) { ++s.modRunsSeen; return; }
    }
    if (!s.settled) return;
    const std::string path = eb.FullPath(op, 12);
    const uint32_t h = Fnv1a32(LevelData::NormalizeOpPath(path).c_str());
    auto it = s.info.find(h);
    if (it == s.info.end()) {
        OpInfo oi;
        oi.path = LevelData::Lower(path);
        UClass* cls = eb.ClassOf(op);
        oi.cls = cls ? eb.Name(cls) : "?";
        oi.policy = LevelData::PolicyOf(cls);
        it = s.info.emplace(h, std::move(oi)).first;
    }
    const double now = EngineBridge::NowMs();
    auto bump = [&](Count& c) { if (!c.runs) c.firstMs = now; ++c.runs; if (skippedHere) ++c.skipped; c.lastMs = now; };
    bump(s.pending[h]);
    bump(s.totals[h]);
    for (Peer& p : s.peers) if (p.known && p.mapHash == s.mapHash && now >= p.compareFromMs) bump(p.mine[h]);
}

void Tick() {
    if (!Counting()) return;
    EngineBridge& eb = EngineBridge::Get();
    EnsureWorld();
    State& s = St();
    NetManager& net = NetManager::Get();
    const double now = EngineBridge::NowMs();
    // players that left: forget them
    for (int i = 0; i < kMaxPlayers; ++i) {
        Peer& p = s.peers[i];
        if (!p.known) continue;
        const bool there = net.IsHost() ? (i != kSlotHost && net.IsSlotReady(static_cast<uint8_t>(i))) : (i == 0 && (net.IsHandshaken() || net.IsSimulated()));
        if (!there) { Summary(i, "player left"); p = Peer(); }
    }
    if (!InSession() || !eb.InGame() || !s.settled) return;   // v0.18.97: out of a session we only count
    IndexSlice();
    if (now >= s.nextDigestMs) {
        s.nextDigestMs = now + kDigestMs;
        if (!net.IsHost() || net.ConnectedClientCount() > 0) SendDigests(now);
        else { s.pending.clear(); s.startPending = true; }   // nobody to tell yet: a joiner gets our world start first
    }
    if (now >= s.nextCompareMs) {
        s.nextCompareMs = now + kCompareMs;
        for (int i = 0; i < kMaxPlayers; ++i) {
            Peer& p = s.peers[i];
            if (!p.known || p.mapHash != s.mapHash) continue;
            if (!p.preSent && now >= p.compareFromMs) { p.preSent = true; SendRanBefore(i, p.compareFromMs); }   // v0.18.97
            Compare(i, now);
            if (now >= p.summaryMs) { p.summaryMs = now + kSummaryMs; Summary(i, "every 60 s"); }
        }
    }
}

std::string Probe(const std::string& args) {
    State& s = St();
    std::string a = args;
    while (!a.empty() && a.front() == ' ') a.erase(a.begin());
    std::string reply;
    if (a == "on" || a == "off") {
        s.on = a == "on";
        reply = std::string("op net ") + (s.on ? "on" : "off");
    } else if (a.rfind("dump", 0) == 0) {
        const std::string filter = LevelData::Lower(a.size() > 5 ? a.substr(5) : std::string());
        int shown = 0, matched = 0;
        for (auto& kv : s.totals) {
            auto oi = s.info.find(kv.first);
            if (oi == s.info.end() || (!filter.empty() && oi->second.path.find(filter) == std::string::npos && LevelData::Lower(oi->second.cls).find(filter) == std::string::npos)) continue;
            ++matched;
            if (shown++ >= 60) continue;
            char hash[16];
            snprintf(hash, sizeof(hash), "#%08x", kv.first);
            Log("OpNet: dump " + oi->second.cls + " " + oi->second.path + " (" + hash + "): ran " + std::to_string(kv.second.runs) +
                (kv.second.skipped ? " (" + std::to_string(kv.second.skipped) + " skipped by the mod)" : std::string()) +
                " [policy " + LevelData::PolicyName(oi->second.policy) + "]" + Note(&oi->second));
        }
        reply = "dump: " + std::to_string(matched) + " ops match (60 shown)";
    } else {
        int peers = 0;
        for (Peer& p : s.peers) if (p.known) ++peers;
        reply = std::string("op net ") + (s.on ? "on" : "off") + (InSession() ? ", in a session" : ", counting (no session)") + "; world " +
                std::to_string(s.worldSeq) + " " + s.map + (s.settled ? " settled" : " not settled") + "; " + std::to_string(s.totals.size()) +
                " ops ran here; " + std::to_string(s.modRunsSeen) + " runs by the mod itself left out; " + std::to_string(peers) + " peers; " +
                std::to_string(s.flagLines) + " lines; level data " + LevelData::Summary();
    }
    Log("OpNet: probe: " + reply);
    return reply;
}

} // namespace OpNet
} // namespace ME3Coop
