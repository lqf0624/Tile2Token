#pragma once

#include "Core/WindTunnel.h"

namespace TileSim {

// The in-process entry point uses the same request and event runner as TileSimCLI.
// Keep these aliases layout-neutral for existing Core callers.
using SimulationRequest = Core::WindTunnelRunRequest;
using SimulationResult = Core::WindTunnelRunResult;
using Simulator = Core::WindTunnelRunner;
using CaptureMode = Core::WindTunnelCaptureMode;
using ArtifactOutput = Core::WindTunnelArtifactOutput;
using ExecutionMode = Core::ExecutionMode;
using Boundary = Core::SubsystemId;

// Descriptive source-level names. Keep existing wire values for stored traces.
namespace boundary {
inline constexpr Boundary workload = Boundary::S0;
inline constexpr Boundary runtime = Boundary::S1;
inline constexpr Boundary execution = Boundary::S2;
inline constexpr Boundary kv_cache = Boundary::S3;
inline constexpr Boundary device = Boundary::S4;
inline constexpr Boundary collective = Boundary::S5;
inline constexpr Boundary fabric = Boundary::S6;
} // namespace boundary


using Core::write_wind_tunnel_artifacts;

} // namespace TileSim
