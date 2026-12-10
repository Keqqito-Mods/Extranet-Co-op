#pragma once
#include <cstdint>
#include "Core/GameInfo.hpp"

namespace ME3Coop {

// ENet channel layout. The protocol version lives in PacketDefs.hpp (single source of truth).
enum NetworkChannel : uint8_t {
    CH_TRANSFORM = 0,   // Unreliable, sequence-numbered: player transforms (30 Hz), enemy snapshots (10 Hz)
    CH_COMBAT    = 1,   // Reliable: damage reports, power requests/results, fire state, vitals
    CH_WORLD     = 2,   // Reliable: map transitions, sub-level streaming, doors, cutscene, dialogue
    CH_LOBBY     = 3,   // Reliable: handshake, roster, squadmate claims, save transfer
    CH_COUNT     = 4
};

constexpr uint16_t DEFAULT_COOP_PORT = GameInfo::kDefaultPort;   // v0.16.0: 7777 ME3, 7782 ME2, 7781 ME1

} // namespace ME3Coop
