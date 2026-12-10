#pragma once
// StateNet (automation plan item 1, docs/COORDINATOR/AUTOMATION_PLAN.md; DECISIONS 054549c3): the cross-screen state diff,
// shared by every game. OpNet compares Kismet op counts; StateNet compares world state. Each screen's game layer reports the
// state of the actors it tracks (Report*), every second each screen sends its newest values to its peers (StateDigest: the host
// to every client, a client to the host), and both sides compare. A difference that lasts kPersistMs logs one line:
//     StateNet: DIVERGE <name> <field> host=<v> client=<v> (Player <n>)
// and, when it clears, `StateNet: CONVERGE <name> <field> after <s> s (Player <n>)`. Diagnostic only: nothing acts on it.
// Game thread only. Nothing here touches engine memory: the providers read the engine, StateNet only keeps numbers.
//
// A game wires it with: Initialize() once (registers the packet handler), its own provider calling Report*() from its tick,
// and Tick() once per tick after the provider. ME3's provider lives in src/Game/LE3, the ports' in src/Game/Port.
//
// Rules for providers (they decide what is compared; StateNet only compares what both screens report):
// * NAME every actor by something that is the same on every screen: its tag or full path (EngineBridge::FullName / the
//   streaming level + object name), or the mod's own network id for spawned actors ("enemy#<id>"). Never by address or by a
//   spawned object's numbered name (those differ per screen). Names are case-insensitive (hashed lower case).
// * Report the SAME actor set and fields on every screen; a screen that can't read a field for an actor reports nothing for it.
// * Refresh every reported value at least every kRefreshMs (round robin is fine: e.g. 8-16 values per tick). A value that
//   isn't refreshed for kStaleMs is dropped, and then counts as missing only for Field::Present (see below).
// * Field::Present (a = 1): report it for actors whose existence is the point (destructibles, pickups, vehicles, spawned
//   enemies). If the peer reports Present for a name we haven't reported for kStaleMs, that is `present host=1 client=0`.
//   For every other field a missing value on one side is simply not compared.
// * Keep it cheap: no work in the ProcessEvent hot path; IsA before subclass fields; liveness through GObjects.
// * Skip what each screen legitimately does on its own (ambient loops, the local player's own camera, a client's hidden
//   Shepard copy) rather than reporting it.

#include <cstdint>
#include <string>

namespace ME3Coop {
namespace StateNet {

// Wire values (StateNetEntry.field): never renumber, append only.
enum class Field : uint8_t {
    Present  = 1,   // a = 1 while the actor exists (and isn't destroyed/pending kill)
    Hidden   = 2,   // a = bHidden (or the game's own "not shown" state), 0/1
    Location = 3,   // a, b, c = X, Y, Z in whole units; differs when farther apart than kLocationTolerance
    Health   = 4,   // a = health in per-mille of max (0..1000), b = shields per-mille (or -1); differs by more than 50
    Cover    = 5,   // a = cover state (game's own enum value: 0 = not in cover), b = cover action/lean, c = the game's extra
    Crouch   = 6,   // a = 0/1
    Weapon   = 7,   // a = Fnv1a32 of the current weapon's class name, lower case (0 = none); use ReportText for the name
    Anim     = 8,   // a = a game-defined anim state worth comparing (e.g. a hash of the playing custom action / special move)
    Vehicle  = 9,   // a = Fnv1a32 of the vehicle's stable name the actor is in (0 = on foot), b = seat index
    Loot     = 10,  // a = taken/opened 0/1, b = count/amount where it has one
    Plot     = 11,  // name "plot.bool.<id>" / "plot.int.<id>" / "plot.float.<id>"; a = value (float: x1000)
    Text     = 12,  // a = Fnv1a32 of a string the mod draws (name tag, banner), via ReportText
    Mode     = 13,  // a = a game/session mode worth comparing (game mode, cinematic, conversation id), b/c game-defined
    Custom   = 14,  // a, b, c game-defined; compared exactly
};

constexpr double kRefreshMs = 6000.0;          // providers refresh each value at least this often
constexpr double kStaleMs = 12000.0;           // a value not refreshed for this long is dropped
constexpr double kPersistMs = 5000.0;          // a difference must last this long before DIVERGE is logged
constexpr int32_t kLocationTolerance = 250;    // units (puppets trail the host by the 100 ms interpolation buffer and more)
constexpr int32_t kHealthTolerance = 50;       // per-mille

void Initialize();                             // registers StateDigest (game layer's init)
void Tick();                                   // game thread, once per tick after the provider's reports

// Providers (game thread): `name` as described above; values per Field.
void Report(const std::string& name, Field f, int32_t a, int32_t b = 0, int32_t c = 0);
void ReportLocation(const std::string& name, float x, float y, float z);
void ReportText(const std::string& name, Field f, const std::string& text);   // a = hash; the text is kept for our log line

// v0.21.26 (me3-qa 001902: "STUCK loading ... host: unknown (no report)" through a mission load): Field::Mode values travel and
// are kept across worlds and loads (a mode-only digest goes out every second while our world isn't settled), so a screen that
// is loading still sees the other's mode; every other field stays per world as before.
// The newest value a peer reported (item 2, the stuck watchdog: "the host's matching state"). peer = the slot index
// (a client asks for the host with kSlotHost). False when the peer hasn't reported it within kStaleMs.
bool PeerValue(int peer, const std::string& name, Field f, int32_t out[3]);
// Our own newest value (same rules).
bool OwnValue(const std::string& name, Field f, int32_t out[3]);

// `statenet [on|off|status|dump <filter>|diverge]`: the reply line (also logged).
// v0.21.25 (me1-code's request): `statenet fake <name> <field> <a> [<b> [<c>]] [for <seconds 1-600, 30>]` reports that value
// on this screen only, every tick, for that long (a test DIVERGE on demand: e.g. `statenet fake test.barrel present 1`);
// `statenet fake off` ends every fake.
std::string Probe(const std::string& args);

const char* FieldName(Field f);

} // namespace StateNet
} // namespace ME3Coop
