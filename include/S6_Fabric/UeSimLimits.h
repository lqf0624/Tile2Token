#pragma once
#include <cstdint>

// Session budgets of the TileSim fixed-route IPDC bridge, independent of the
// number of PDCs active inside one endpoint's unmodified PdsManager.
namespace TileSim::Fabric::UeSimLimits {
inline constexpr uint32_t endpoints = 64;
inline constexpr uint32_t nodes = 256;
inline constexpr uint32_t edges = 512;
inline constexpr uint32_t inflight = 512;
inline constexpr uint32_t submissions = 65536;
inline constexpr uint64_t session_bytes = 512ULL << 20;
inline constexpr uint64_t events = 32000000;
} // namespace TileSim::Fabric::UeSimLimits
