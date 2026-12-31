#include "LevelData.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <sstream>
#include <unordered_map>

#include "Core/Config.hpp"
#include "Core/GameInfo.hpp"
#include "Core/Log.hpp"
#include "EngineBridge.hpp"

namespace ME3Coop {
namespace LevelDataBlob { extern const char* const kLines[]; extern const size_t kLineCount; }

namespace LevelData {
namespace {
struct Store {
    bool loaded = false;
    std::string version, game, date, commit, source;
    std::unordered_map<std::string, Policy> policies;            // lower-case class name
    std::vector<Gate> gates;
    std::unordered_map<std::string, size_t> gateByTarget;        // first gate per target
    std::vector<Group> groups;
    std::unordered_multimap<std::string, size_t> groupsByMatinee;
    std::vector<StreamState> states;
    std::unordered_multimap<std::string, size_t> statesByLevel;
};
Store& S() { static Store s; return s; }

std::vector<std::string> SplitTabs(const std::string& line) {
    std::vector<std::string> f;
    size_t start = 0;
    for (;;) {
        const size_t t = line.find('\t', start);
        f.push_back(line.substr(start, t == std::string::npos ? std::string::npos : t - start));
        if (t == std::string::npos) break;
        start = t + 1;
    }
    return f;
}
std::vector<std::string> SplitList(const std::string& s) {
    std::vector<std::string> out;
    std::stringstream ss(s);
    std::string item;
    while (std::getline(ss, item, ',')) if (!item.empty()) out.push_back(item);
    return out;
}
Policy ParsePolicy(const std::string& p) {
    if (p == "host_only") return Policy::HostOnly;
    if (p == "replay") return Policy::Replay;
    if (p == "send_result") return Policy::SendResult;
    if (p == "local") return Policy::Local;
    if (p == "guard") return Policy::Guard;
    return Policy::Unknown;
}

void AddLine(Store& s, const std::string& raw) {
    std::string line = raw;
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
    if (line.empty() || line[0] == '#') return;
    const auto f = SplitTabs(line);
    auto at = [&](size_t i) -> const std::string& { static const std::string empty; return i < f.size() ? f[i] : empty; };
    if (f[0] == "V") { s.version = at(1); s.game = at(2); s.date = at(3); s.commit = at(4); return; }
    if (f[0] == "P" && f.size() >= 3) { s.policies[Lower(at(1))] = ParsePolicy(at(2)); return; }
    if (f[0] == "G" && f.size() >= 5) {
        Gate g;
        g.level = at(1);
        g.plotBool = static_cast<uint32_t>(std::strtoul(at(2).c_str(), nullptr, 10));
        g.gateOp = at(3);
        g.target = at(4);
        g.shape = at(5);
        g.clearedElsewhere = at(6) == "1";
        s.gateByTarget.emplace(g.target, s.gates.size());
        s.gates.push_back(std::move(g));
        return;
    }
    if (f[0] == "M" && f.size() >= 5) {
        Group g;
        g.level = at(1);
        g.matinee = at(2);
        g.group = at(3);
        g.actors = SplitList(at(4));
        s.groupsByMatinee.emplace(g.matinee, s.groups.size());
        s.groups.push_back(std::move(g));
        return;
    }
    if (f[0] == "S" && f.size() >= 4) {
        StreamState st;
        st.level = at(1);
        st.owner = at(2);
        st.state = at(3);
        st.in = SplitList(at(4));
        st.visible = SplitList(at(5));
        st.visibleSoon = SplitList(at(6));
        st.load = SplitList(at(7));
        s.statesByLevel.emplace(st.level, s.states.size());
        s.states.push_back(std::move(st));
    }
    // other record types: a later format version; skipped
}
} // namespace

const char* PolicyName(Policy p) {
    switch (p) {
        case Policy::HostOnly: return "host_only";
        case Policy::Replay: return "replay";
        case Policy::SendResult: return "send_result";
        case Policy::Local: return "local";
        case Policy::Guard: return "guard";
        default: return "unknown";
    }
}

std::string Lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

void Load() {
    Store& s = S();
    if (s.loaded) return;
    // a file next to the ASI replaces the built-in data (tests with new data, no rebuild)
    std::wstring dir = Config::Path();
    const size_t slash = dir.find_last_of(L"\\/");
    dir = slash == std::wstring::npos ? std::wstring(L".") : dir.substr(0, slash);
    const std::wstring path = dir + L"\\" ME_COOP_MOD_NAME_W L".leveldata.tsv";
    if (FILE* f = _wfopen(path.c_str(), L"rb")) {
        std::string text;
        char buf[65536];
        for (size_t n; (n = fread(buf, 1, sizeof(buf), f)) > 0;) text.append(buf, n);
        fclose(f);
        std::stringstream ss(text);
        std::string line;
        while (std::getline(ss, line)) AddLine(s, line);
        s.source = "from " ME_COOP_MOD_NAME ".leveldata.tsv";
    } else {
        for (size_t i = 0; i < LevelDataBlob::kLineCount; ++i) AddLine(s, LevelDataBlob::kLines[i]);
        s.source = "built in";
    }
    s.loaded = true;
    Log("LevelData: " + Summary());
}

bool Loaded() { return S().loaded; }

std::string Summary() {
    const Store& s = S();
    return "v" + (s.version.empty() ? std::string("?") : s.version) + " " + s.game + " " + s.date + " (census " + s.commit + "): " +
           std::to_string(s.policies.size()) + " policies, " + std::to_string(s.gates.size()) + " gate rows, " +
           std::to_string(s.groups.size()) + " matinee groups, " + std::to_string(s.states.size()) + " streaming states (" + s.source + ")";
}

Policy PolicyOfClassName(const std::string& className) {
    const Store& s = S();
    auto it = s.policies.find(Lower(className));
    return it == s.policies.end() ? Policy::Unknown : it->second;
}

Policy PolicyOf(UClass* cls) {
    static std::unordered_map<UClass*, Policy> s_cache;   // game thread only (OpNet); a class freed and reused: the name decides again
    static std::unordered_map<UClass*, std::string> s_names;
    if (!cls) return Policy::Unknown;
    EngineBridge& eb = EngineBridge::Get();
    const std::string name = eb.Name(cls);
    auto it = s_cache.find(cls);
    if (it != s_cache.end() && s_names[cls] == name) return it->second;
    Policy p = Policy::Unknown;
    UClass* c = cls;
    bool gone = false;
    for (int depth = 0; c && depth < 16 && p == Policy::Unknown; ++depth) {
        p = PolicyOfClassName(eb.Name(c));
        c = eb.SuperClassOf(c, &gone);
    }
    if (gone && p == Policy::Unknown) return p;   // v0.21.336 (E4681-1): its parents couldn't be asked, so not remembered
    if (s_cache.size() > 4096) { s_cache.clear(); s_names.clear(); }
    s_cache[cls] = p;
    s_names[cls] = name;
    return p;
}

const Gate* GateTargeting(const std::string& opPath) {
    const Store& s = S();
    auto it = s.gateByTarget.find(Lower(opPath));
    return it == s.gateByTarget.end() ? nullptr : &s.gates[it->second];
}

std::vector<const Gate*> GatesOnBool(uint32_t plotBool) {
    std::vector<const Gate*> out;
    for (const Gate& g : S().gates) if (g.plotBool == plotBool) out.push_back(&g);
    return out;
}

std::vector<const Group*> GroupsOf(const std::string& matineePath) {
    const Store& s = S();
    std::vector<const Group*> out;
    auto r = s.groupsByMatinee.equal_range(Lower(matineePath));
    for (auto it = r.first; it != r.second; ++it) out.push_back(&s.groups[it->second]);
    return out;
}

std::vector<const StreamState*> StatesOf(const std::string& level) {
    const Store& s = S();
    std::vector<const StreamState*> out;
    auto r = s.statesByLevel.equal_range(Lower(level));
    for (auto it = r.first; it != r.second; ++it) out.push_back(&s.states[it->second]);
    return out;
}

std::string NormalizeOpPath(const std::string& path) {
    static const char* kRuntime[] = { "sequencereference_", "prefabsequence_", "prefabinstance_" };
    const std::string low = Lower(path);
    std::string out;
    size_t start = 0;
    while (start <= low.size()) {
        size_t dot = low.find('.', start);
        if (dot == std::string::npos) dot = low.size();
        std::string part = low.substr(start, dot - start);
        const size_t dup = part.find("_attachdup_");
        if (dup != std::string::npos) part = part.substr(0, dup + 11) + "#";
        for (const char* k : kRuntime)
            if (part.rfind(k, 0) == 0) { part = std::string(k) + "#"; break; }
        out += (out.empty() ? "" : ".") + part;
        start = dot + 1;
    }
    return out;
}

} // namespace LevelData
} // namespace ME3Coop
