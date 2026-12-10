// StuckWatch: see StuckWatch.hpp.
#include "StuckWatch.hpp"

#include <cstdio>
#include <cstdlib>
#include <string>

#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Network/PacketDefs.hpp"
#include "EngineBridge.hpp"
#include "StateNet.hpp"

namespace ME3Coop {
namespace StuckWatch {
namespace {

Kind s_kind = Kind::None;          // this tick's observation
uint32_t s_id = 0;
std::string s_detail;

double s_since = 0;                // when our player last lost control (0 = has it)
Kind s_runKind = Kind::None;       // the newest kind of this run
double s_kindSince = 0;            // v0.21.155: when the run's newest kind began
bool s_logged = false;
double s_lastLogMs = 0;
double s_hostMatchedMs = -1e9;     // a client: when the host was last in the same state
int s_stuckLines = 0;
bool s_enabled = true;
// v0.21.152 (me1-qa 001923: the ports' own lift now clears the probe's black screen within 5 s, so it can't test STUCK any more):
// `stuck fake <kind> [seconds 1-600, 30]` overrides the game layer's observation with that kind until then (`stuck fake off` ends it)
Kind s_fakeKind = Kind::None;
double s_fakeUntilMs = 0;

bool Holds(Kind k) { return k != Kind::None && k != Kind::Menu && k != Kind::Dead; }
bool SharedKind(Kind k) { return k == Kind::Conversation || k == Kind::Cinematic || k == Kind::Loading; }
bool HostLogs(Kind k) { return k == Kind::OrphanFade || k == Kind::OrphanInput; }

std::string Secs(double ms) {
    char b[32];
    std::snprintf(b, sizeof(b), "%.0f", ms / 1000.0);
    return b;
}

std::string HostModeText(bool& have, Kind& hk, uint32_t& hid) {
    int32_t v[3] = {};
    have = StateNet::PeerValue(kSlotHost, "mode.player1", StateNet::Field::Mode, v);
    if (!have) return "unknown (no report)";
    hk = static_cast<Kind>(static_cast<uint8_t>(v[0]));
    hid = static_cast<uint32_t>(v[1]);
    char b[64];
    std::snprintf(b, sizeof(b), "%s id %08x", KindName(hk), hid);
    return b;
}

void EndRun(double now) {
    if (s_logged) Log("StuckWatch: UNSTUCK after " + Secs(now - s_since) + " s (" + KindName(s_runKind) + ")");
    s_since = 0;
    s_kindSince = 0;
    s_runKind = Kind::None;
    s_logged = false;
}

} // namespace

const char* KindName(Kind k) {
    switch (k) {
    case Kind::None: return "none";
    case Kind::Conversation: return "conversation";
    case Kind::Cinematic: return "cinematic";
    case Kind::Loading: return "loading";
    case Kind::Menu: return "menu";
    case Kind::InputOff: return "input-off";
    case Kind::OrphanFade: return "orphan-fade";
    case Kind::OrphanInput: return "orphan-input";
    case Kind::Dead: return "dead";
    case Kind::Other: return "other";
    }
    return "?";
}

void Observe(Kind kind, uint32_t id, const std::string& detail) {
    if (s_fakeUntilMs > 0) {
        if (EngineBridge::NowMs() < s_fakeUntilMs) { s_kind = s_fakeKind; s_id = 0; s_detail = "probe 'stuck fake'"; return; }
        s_fakeUntilMs = 0;
    }
    s_kind = kind;
    s_id = id;
    s_detail = detail;
}

void Reset() {
    s_since = 0;
    s_kindSince = 0;
    s_runKind = Kind::None;
    s_logged = false;
    s_hostMatchedMs = -1e9;
    s_kind = Kind::None;
    s_id = 0;
    s_detail.clear();
}

void Tick() {
    NetManager& net = NetManager::Get();
    const bool host = net.IsHost();
    if (!host && !net.IsClient()) { if (s_since != 0 || s_logged) Reset(); return; }
    const double now = EngineBridge::NowMs();
    const uint8_t slot = net.MySlot();
    StateNet::Report("mode.player" + std::to_string(slot + 1), StateNet::Field::Mode, static_cast<int32_t>(s_kind), static_cast<int32_t>(s_id));
    if (!s_enabled) return;

    bool haveHost = false;
    Kind hk = Kind::None;
    uint32_t hid = 0;
    std::string hostText = host ? std::string("we are the host") : HostModeText(haveHost, hk, hid);
    // v0.21.148 (me2-qa 001900: a client left on ME2's pre-mission Powers screen while the host's boarding conversation ran): a
    // client in a menu while the host is in a conversation or cinematic counts (a menu alone never does)
    const bool menuDuringHostScene = !host && s_kind == Kind::Menu && haveHost && (hk == Kind::Conversation || hk == Kind::Cinematic);
    if (!Holds(s_kind) && !menuDuringHostScene) { if (s_since != 0) EndRun(now); return; }
    if (s_since == 0) s_since = now;
    if (s_kindSince == 0 || s_kind != s_runKind) s_kindSince = now;
    s_runKind = s_kind;
    if (host) {
        if (!HostLogs(s_kind)) return;
    } else {
        // v0.21.148: a black screen the host has up too is the host's (mirrored here; the host's own line covers it)
        const bool same = haveHost && hk == s_kind && (SharedKind(s_kind) || s_kind == Kind::OrphanFade) && (s_id == 0 || hid == 0 || s_id == hid);
        if (same) s_hostMatchedMs = now;
        if (now - s_hostMatchedMs < kGraceMs) return;   // the host is (or just was) in the same state: not stuck
    }
    // v0.21.155 (me1-qa 001962, 001914: the host's 'STUCK orphan-fade for 30 s' the moment its landing cinematic ended, the
    // black screen down 2 s later): an orphan kind counts from when it began, not from the scene before it
    const double dur = now - (HostLogs(s_kind) ? s_kindSince : s_since);
    if (dur < kStuckMs) return;
    if (s_logged && now - s_lastLogMs < kRepeatMs) return;
    s_logged = true;
    s_lastLogMs = now;
    ++s_stuckLines;
    char idb[16];
    std::snprintf(idb, sizeof(idb), "%08x", s_id);
    Log("StuckWatch: STUCK " + std::string(KindName(s_kind)) + " for " + Secs(dur) + " s (" + (s_detail.empty() ? std::string("-") : s_detail) +
        ", id " + idb + "; host: " + hostText + ")");
}

std::string Probe(const std::string& args) {
    std::string out;
    if (args == "off") { s_enabled = false; out = "StuckWatch: off"; }
    else if (args == "on") { s_enabled = true; out = "StuckWatch: on"; }
    else if (args.rfind("fake", 0) == 0) {
        std::string rest = args.substr(4);
        while (!rest.empty() && rest[0] == ' ') rest.erase(0, 1);
        std::string kindName = rest.substr(0, rest.find(' '));
        double secs = 30;
        if (rest.find(' ') != std::string::npos) secs = std::atof(rest.substr(rest.find(' ') + 1).c_str());
        secs = secs < 1 ? 1 : secs > 600 ? 600 : secs;
        if (kindName == "off" || kindName.empty()) { s_fakeUntilMs = 0; out = "StuckWatch: fake off"; }
        else {
            Kind k = Kind::None;
            for (int i = 1; i <= 9; ++i) if (kindName == KindName(static_cast<Kind>(i))) k = static_cast<Kind>(i);
            if (k == Kind::None) out = "StuckWatch: fake: unknown kind '" + kindName + "' (conversation, cinematic, loading, menu, input-off, orphan-fade, orphan-input, dead, other)";
            else { s_fakeKind = k; s_fakeUntilMs = EngineBridge::NowMs() + secs * 1000.0; out = "StuckWatch: fake " + std::string(KindName(k)) + " for " + std::to_string(static_cast<int>(secs)) + " s"; }
        }
    }
    else {
        const double now = EngineBridge::NowMs();
        out = std::string("StuckWatch: ") + (s_enabled ? "on" : "off") + ", now " + KindName(s_kind) +
              (s_detail.empty() ? std::string() : " (" + s_detail + ")") +
              (s_since != 0 ? ", no control for " + Secs(now - s_since) + " s" : std::string()) +
              (s_logged ? ", STUCK logged" : "") + ", " + std::to_string(s_stuckLines) + " STUCK line(s) this run";
    }
    Log(out);
    return out;
}

} // namespace StuckWatch
} // namespace ME3Coop
