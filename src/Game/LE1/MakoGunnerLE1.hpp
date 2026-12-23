#pragma once
// v0.20.113 (D2, the user's decisions 11 Nov 2026; docs/LE1/DESIGN_mako_gunner_2026-11-11.md): the Mako gunner seat.
// While the host drives the Mako, one co-op player takes the gun with a key press (H by default: the first key of
// HJLUYNBOP the game's Vehicle mode doesn't bind; again to leave). Its own game keeps its
// view on its copy of the host's Mako; its mouse turns its camera, and its copy's turret follows natively. It sends its aim (the
// point its view centre hits) and its fire keys to the host ~30 times a second (MakoGunnerPacket). The host's turret, cannon and
// machine gun then follow the gunner's aim and fire keys (EngineBridgeGame.cpp's detour: the turret's and cannon's
// GetPlayerViewPoint reads, BioWeaponRanged.GetAdjustedAim, BioVehicleBase.Tick's fire bits) while the host only drives. No aim
// for 1 s: the guns go back to the host until it comes back; 10 s: the seat is free again. The seat ends when the host leaves the
// Mako, a scene starts or the world changes. A client's own copy never fires (its shots would hit its local copies).

#include <cstdint>
#include <string>

#include "EngineBridge.hpp"

namespace ME3Coop {
namespace MakoGunnerLE1 {

// Game thread, every tick (PortGame::ProbeTick): handlers on the first call, then the host's or the client's side.
void Tick();
// Probe `mako seat [info|toggle|mute <s>|look <yaw deg> [pitch deg]]` (Stage1Probe): the state, the seat key's press, a
// client's aim held back for <s> s (the host's fallback), a client's view turn (the relay has no mouse).
void Probe(const std::string& arg);
// v0.20.136 (client): ms since the host's last seat state (it sends one every second while it drives the Mako); 1e9 = never
double MsSinceHostInMako();
// v0.21.203 (client): the players on foot while the host drives (bit = slot), from the host's last seat state
uint32_t HostFootMask();
// v0.21.275: a vehicle behaviour's health, maximum and shields (-1 where unread); false if its health can't be read
bool ReadVehicleVitals(UObject* behavior, float& health, float& healthMax, float& shields);

} // namespace MakoGunnerLE1
} // namespace ME3Coop
