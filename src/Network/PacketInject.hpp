#pragma once
// Builds synthetic packets for the single-PC test harness (v0.6.0).
//
// Probe file line: inject <packet> [key=value ...]   e.g.  inject vitals slot=1 downed=1 health=0
// The result goes to NetManager::InjectPacket, which runs PacketRules on it and dispatches it like
// a received packet. No engine code here, so ProtocolTests exercise every builder natively.
// Stage 1 items add a builder here together with their packet.

#include <cstdint>
#include <string>
#include <vector>

namespace ME3Coop {

struct InjectSpec {
    uint8_t fromSlot = 1;          // sender slot for client -> host packets (ignored on a simulated client)
    std::vector<uint8_t> bytes;    // wire bytes, type byte first
    // Input for "handshake": this game's DLC folders (name, TOC CRC), which dlc=self expands to.
    std::vector<std::pair<std::string, uint32_t>> selfDlc;
    // Input for "transform": our own pawn's position and yaw, the defaults for x/y/z/yaw.
    bool haveSelfPos = false;
    float selfPos[3] = { 0, 0, 0 };
    int32_t selfYaw = 0;
};

bool BuildInjectPacket(const std::string& line, InjectSpec& out, std::string& error);

// v0.21.29 (me2-code, me2-qa 001925: `inject claim squad=tali` claimed Thane in ME2): a game's own squad names and ids for every
// `squad=` argument (the ports register PortGame::IdFromName); without one, ME3's names. Numbers are taken as they are (0-31).
using SquadNameFn = bool (*)(const std::string& name, uint8_t& id);
void SetSquadNameResolver(SquadNameFn fn);
const char* InjectHelp();          // one line per packet name and its keys

} // namespace ME3Coop
