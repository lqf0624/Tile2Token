# Changes

## 0.0.1 · Unreleased CPU preview

- Add five model presets, 16-rank ring communication profiles and a common CPU verification command.
- Follow a simulated request from tile-granularity compute through network flow completion to output tokens.
- Compare Dense, MoE, fixed Prefill/Decode placement and Tile examples without loading model weights.
- Reproduce the grouping experiment in the [English](README.md) and [Chinese](README.zh-CN.md) guides.
- Build a standalone C++17 client with the installed `TileSim::TileSim` target. Existing CLI and C++ names are retained.

The example latencies are uncalibrated simulation outputs. External backend binaries, measured workloads and optional Cycle RTL are outside this snapshot.
