#pragma once
// ME2 v0.21.54: StateNetLE2.cpp's own StateNet values (res.*, stream.*). v0.21.58: the last res.* values it read, put back into a new
// inventory (ClientDeathLE2: a death on a client's screen destroys its pawn's inventory).
#include <string>

#include "SdkLayout.hpp"

namespace ME3Coop {
namespace StateNetLE2 {
// Game thread. Sets inv's resources to the values last read from pawn's inventory in this world; says what it changed or why not.
std::string RestoreResources(APawn* pawn, UObject* inv);
} // namespace StateNetLE2
} // namespace ME3Coop
