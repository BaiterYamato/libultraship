#pragma once

#include <cstdint>

namespace Fast {
// Used only in the private FastFogFlow snapshot, outside the provider API: FastFogFlow::air, shaft and shaftHeight
// carry the upper-air profile the provider submitted. The renderer keeps no scene-specific values.
inline constexpr uint32_t AirProfileFlowFlag = 0x40000000u;
}
