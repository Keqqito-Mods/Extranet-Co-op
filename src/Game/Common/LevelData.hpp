#pragma once
// LevelData (census step #3, docs/research/DESIGN_level_data_and_op_net.md): the level census's lookups, built into the ASI by
// scripts/gen_leveldata.py (src/Game/<Game>/LevelDataBlob.cpp), or read from <Mod>.leveldata.tsv next to the ASI when that
// file exists (tests with new data, no rebuild). Load() runs once on the init thread; everything else is read-only after it,
// so any thread may read. All paths are full object paths in lower case (EngineBridge::FullPath(obj, 12), lowered).
// Shared by every game: no engine calls here except PolicyOf's walk up a class (game thread).

#include <cstdint>
#include <string>
#include <vector>

namespace ME3Coop {
struct UObject;
using UClass = UObject;

namespace LevelData {

enum class Policy : uint8_t { Unknown = 0, HostOnly, Replay, SendResult, Local, Guard };
const char* PolicyName(Policy p);

struct Gate {                  // a run-once gate: plot bool -> one op it guards
    std::string level;
    uint32_t plotBool = 0;
    std::string gateOp;        // the gate (ME3 SequenceReference, ME1 PMCheckState, ME2 inline sequence)
    std::string target;        // the op it guards
    std::string shape;         // first_time_output | check_then_set | inline
    bool clearedElsewhere = false;
};
struct Group {                 // a matinee group fed by several actors
    std::string level, matinee, group;
    std::vector<std::string> actors;   // object names in that level
};
struct StreamState {           // a named streaming state (BioTriggerStream / BioWorldInfo)
    std::string level, owner, state;
    std::vector<std::string> in, visible, visibleSoon, load;
};

void Load();                                   // init thread, once
bool Loaded();
std::string Summary();                         // "v1 LE3 2026-11-07 (abc1234): N policies, ..."

Policy PolicyOfClassName(const std::string& className);   // exact name (case-insensitive), Unknown if none
Policy PolicyOf(UClass* cls);                  // game thread: exact class, else the first parent with a row; cached per class
const Gate* GateTargeting(const std::string& opPath);              // the gate guarding this op, or nullptr
std::vector<const Gate*> GatesOnBool(uint32_t plotBool);            // v0.21.302: the run-once gates on this plot bool
std::vector<const Group*> GroupsOf(const std::string& matineePath);
std::vector<const StreamState*> StatesOf(const std::string& level);

// Lower case, runtime copy numbers removed (SequenceReference_N, PrefabSequence_N, PrefabInstance_N -> "#"; _AttachDup_N ->
// _AttachDup_#), as ME3's KismetSync::NormalizePath. The op net hashes this (Fnv1a32).
std::string NormalizeOpPath(const std::string& fullPath);
std::string Lower(std::string s);

} // namespace LevelData
} // namespace ME3Coop
