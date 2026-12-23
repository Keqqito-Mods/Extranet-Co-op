#pragma once
// v0.21.318 (user decision 22 Dec ~11:47: "Grenades should function the same for everyone."): grenades in co-op.
// Design: docs/LE1/DESIGN_grenades_2026-12-22.md. v0.21.319: over the wire (GrenadePacket).

#include <string>

#include "EngineBridge.hpp"

namespace ME3Coop {
namespace GrenadeLE1 {

// A grenade from our Shepard's launcher (the only pawn with one), started at `from` towards `target`. copy = only to look at: it touches
// nothing, never goes off by itself and stays until Blast.
UObject* Launch(const FVector& from, const FVector& target, bool copy, std::string& how);
// A copy's end: the blast's look and sound at `at`, no damage; the copy goes.
bool Blast(UObject* projectile, const FVector& at, std::string& how);

void Tick();                          // game thread (PortGame::ProbeTick)
bool RequestThrow(const char* how);   // client playing a squadmate: throw one, or set off our own; false = nothing sent

void Probe(const std::string& arg);   // game thread: `grenade throw|copy <pawn> [units]`, `grenade boom`, `grenade list`, `grenade ask`

} // namespace GrenadeLE1
} // namespace ME3Coop
