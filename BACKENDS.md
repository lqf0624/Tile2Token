# Optional CPU backends

[Project site](https://lqf0624.github.io/Tile2Token/) · [中文主页](https://lqf0624.github.io/Tile2Token/zh/) · [Interactive tile experiment](https://lqf0624.github.io/Tile2Token/#experiment)

Start with the [built-in examples](README.md#start). The public snapshot runs those examples on its own. An external network backend replaces the service of a selected domain. TileSight supplies an operator cost before the simulation starts.

| Backend | Pinned source | Additional integration required |
| --- | --- | --- |
| SUE-Sim | [kaima2022/SUE-Sim](https://github.com/kaima2022/SUE-Sim/tree/236a5f3c64c0033c03f9e0ea2d494cc23c45d086) | ns-3 observation or step driver, matching manifest and libraries |
| UE-Sim | [kaima2022/UE-Sim](https://github.com/kaima2022/UE-Sim/tree/862dd2b346a6f89e377bb67b46716f101ed465cc) | ns-3 IPDC driver, launcher, manifest and libraries |
| Soft-UE | [lipu0324/Soft-UE](https://github.com/lipu0324/Soft-UE/tree/4a4e6d874909720097b1ae20302a538a97116976) | PDC driver, two retirement patches, launcher and manifest |
| TileSight | [tile-ai/TileSight](https://github.com/tile-ai/TileSight/tree/75428c41b7a1127497151a3db4316a1223d342cf) | Python adapter for a matching attention output projection |

**What you need separately.** The CPU release includes the network client and the device profile reader. The upstream repositories, development adapters, patches and their validation fixtures are outside this snapshot. Upstream checkouts alone cannot run the integration commands below. Use them only if you have a matching adapter checkout. The standalone release has no submodule setup step.

Review the upstream licenses, notices and local changes before sharing a build. Project licensing does not grant rights to third-party code. Follow [trusted input guidance](SECURITY.md). Hashes detect drift but cannot establish trust. Keep a sealed backend at its original path with its launcher, driver sources, shared libraries and manifest.

## Build and check an adapter

From the source root after the README quick start, use Bash and a fresh output directory. Set `ADAPTERS` to the absolute root of a separately supplied development checkout with its original directory layout. Each recipe is independent.

```sh
set -eu
: "${ADAPTERS:?Set ADAPTERS to the development checkout}"
CLI="$PWD/stage/bin/TileSimCLI"
test -x "$CLI"
OUT=$(mktemp -d)
export CUDA_VISIBLE_DEVICES=""
```

### Scale-out with UE-Sim

Use Python, CMake, Ninja, tar and a C++20 compiler. Set `UE_ARCHIVE` to the [pinned tarball](https://codeload.github.com/kaima2022/UE-Sim/tar.gz/862dd2b346a6f89e377bb67b46716f101ed465cc). The builder verifies SHA-256 `4d512f25919c6ff7e737d3f3b1b4b29d65ca9166ba707be16dcc4eb4b9dc191e`. The following build initializes both upstream IPDC factories with the typed configuration. Omit `--typed-ipdc` for the unmodified variant and use a different output directory.

```sh
UE="$ADAPTERS/tools/backends/ue_sim"
python3 "$UE/build_online.py" --archive "$UE_ARCHIVE" --out "$OUT/ue" --typed-ipdc --jobs 1
python3 "$UE/check_online.py" --backend "$OUT/ue/ue-sim-online" --cli "$CLI" --out "$OUT/check-ue"
```

The check also uses the development Soft-UE scenario helper and SUE example inputs. It exercises native segmentation, per-hop queues, serialization, propagation and completion feedback on lossless unicast routes. IPDC here does not model TPDC retransmission or send explicit congestion callbacks.

### Scale-out with Soft-UE

Set `SOFT_SRC` to the pinned Git checkout. The builder exports a copy, verifies the original PDC source and applies `ack-retirement.patch` and `control-retirement.patch` in that copy. It uses Git, Python, g++ with C++17 and pthreads.

```sh
SOFT="$ADAPTERS/tools/backends/softue"
python3 "$SOFT/build_online.py" --source "$SOFT_SRC" --output "$OUT/softue-online"
python3 "$SOFT/check_online.py" --backend "$OUT/softue-online" --cli "$CLI" --out "$OUT/check-soft"
```

The native handshake, send window, ACKs and control packets affect progress. For a first check use two endpoints connected to one switch, equal link rates and zero loss. Check reported backpressure in the completion interval. Adding the same wait again to request latency double counts it.

### Configure a scale-out domain

For a trusted existing topology, put `network_type` on the **domain** and execution paths on the **binding**. Keep endpoints and intermediate switches in `member_devices` and assign their links to that domain. The UE-Sim fragment below uses placeholders for paths. Replace them before running.

```json
{
  "domains": [{
    "domain_id": "so0", "domain_type": "scale_out", "network_type": "ue",
    "member_devices": ["gpu0", "gpu1", "switch0"],
    "module_binding": "ue_sim_scale_out_online_des",
    "default_fidelity": "des", "failure_policy": "fail_closed"
  }],
  "module_bindings": [{
    "module_name": "ue_sim_scale_out_online_des",
    "module_version": "native-online-v1", "module_kind": "scale_out",
    "config_profile": "default",
    "override_params": {
      "service_mode": "native_online", "online_mode": "scalar",
      "python_executable": "/usr/bin/python3",
      "adapter_script": "/configure/tools/backends/ue_sim/launch_online.py",
      "backend_executable": "/configure/ue/ue-sim-online",
      "work_directory": "/configure/new-session-root"
    }
  }]
}
```

Replace only the corresponding arrays under `topology`. For Soft-UE change both binding names to `softue_scale_out_online_des`, omit `online_mode` and select the Soft-UE launcher and binary. Keep `network_type` set to `ue`. For UE-Sim, `causal_batch` can batch same-time submissions in one domain. Compare its completion times and byte counts against `scalar` with the same inputs and a new session directory.

Set `INPUT` to a workload configuration pointing at the completed topology. Use the same public entry as the CPU examples.

```sh
python3 -B -S scripts/run_workload.py --cli "$CLI" --config "$INPUT" --out "$OUT/native-run"
```

Read `evidence.json` under `evidence.fabric`. Require the expected transfer count, a populated timeline and no fallback. For UE-Sim also inspect the native session's `provenance.json`, `protocol.jsonl`, `transactions.csv` and `links-stats.csv`. A module name by itself does not prove native execution.

### Scale-up with SUE-Sim

Use a dedicated clean pinned Git checkout at `SUE_SRC`. Start with a single communication demand in the observation window. Copy the observer into the upstream scratch directory, leaving the original application and protocol sources unchanged.

```sh
SUE="$ADAPTERS/tools/backends/sue"
test ! -e "$SUE_SRC/scratch/tilesim-sue-driver.cc"
cp "$SUE/tilesim-sue-driver.cc" "$SUE_SRC/scratch/"
cmake -S "$SUE_SRC" -B "$OUT/sue-build" -G Ninja \
  '-DNS3_ENABLED_MODULES=core;network;internet;applications;point-to-point;sue-sim-module' \
  -DNS3_EXAMPLES=OFF -DNS3_TESTS=OFF -DNS3_PYTHON_BINDINGS=OFF
cmake --build "$OUT/sue-build" --parallel 1 \
  --target scratch_SUE-Sim_SUE-Sim scratch_tilesim-sue-driver
```

Set `OBSERVER` and `ORIGINAL` to the absolute executable paths emitted by the build. The seal binds both binaries, the observer source and linked libraries.

```sh
python3 "$SUE/seal_backend.py" --source "$SUE_SRC" --backend "$OBSERVER" --original "$ORIGINAL"
python3 "$SUE/check_native.py" --backend "$OBSERVER" --original "$ORIGINAL" \
  --cli "$CLI" --out "$OUT/check-sue"
```

Use `sue_scale_up_des` for the domain binding and module name, with domain type and module kind `scale_up`. The single-flow route uses `python_executable`, `adapter_script` pointing at `sue/run_window.py`, `backend_executable` pointing at the observer and a fresh `work_directory`. Use one switch, homogeneous access links, integer nanosecond propagation and a 256-byte transaction multiple. Verify the native receive log against the observer and the request completion dependency. The legacy `sue_adapter_stub` is a different model.

For arrivals that depend on previous completions, use a separately built and sealed `tilesim-sue-online-driver.cc` with `dynamic_mode=online_step_v1` and `online_backend_executable`. This bounded step driver preserves the in-flight state between injections. Do not replay a predeclared window when network feedback can change future releases.

### Operator costs with TileSight

Use the pinned clean TileSight Git checkout as `SIGHT_SRC` with NumPy and SciPy available to Python. The development example config targets a singleton TP1 FP16 Prefill projection with M=N=K=8. Supply a matching workload and topology as `WORKLOAD` and `TOPOLOGY`. The README's two-way tensor parallel example will fail this contract. Select a single participant and batch size one, with no prefix reuse, chunking, replayed batches, PD, MoE or competing cost providers.

```sh
python3 -B "$ADAPTERS/scripts/tilesight_backend.py" --source "$SIGHT_SRC" \
  --workload "$WORKLOAD" --topology "$TOPOLOGY" \
  --config "$ADAPTERS/docs/examples/tilesight/config.json" --out "$OUT/sight"
python3 -B -S scripts/run_workload.py --cli "$CLI" \
  --config "$OUT/sight/input.json" --out "$OUT/check-sight"
```

Match the identity in `tilesight.json` against an exact `attention_output` selection in `evidence.resource_operations` of the run's `evidence.json`. Its compute service should equal `body_ps`. The analytical kernel body already accounts for internal overlap. Add the separate launch cost once. This boundary predicts the operator as one service interval and exposes no per-cycle handoff.
