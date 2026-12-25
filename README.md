<h1 align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="assets/tile2token-dark.svg">
    <img src="assets/tile2token.svg" width="410" alt="Tile2Token — Tile · Flow · Token">
  </picture>
</h1>

<p align="center"><img src="assets/institutes.svg" width="500" alt="Institute of Information Engineering · Institute of Microelectronics, Chinese Academy of Sciences"></p>

<p align="center"><strong>A multi-granularity simulator for LLM inference and GPU interconnects</strong></p>

<p align="center">
  <strong>English</strong> · <a href="README.zh-CN.md">简体中文</a>
  &nbsp; / &nbsp;
  <a href="https://lqf0624.github.io/Tile2Token/">Project site</a> ·
  <a href="#interconnects">Interconnects</a> ·
  <a href="#start">Quick start</a> ·
  <a href="#experiment">Reproduce the plot</a> ·
  <a href="#trace">Follow a request</a> ·
  <a href="MODELS.md">Models and validation</a> ·
  <a href="#cpp">C++ API</a>
</p>

**When a GPU finishes a tile, should it communicate immediately or wait for more tiles?** Tile2Token follows that decision through the network to the first token and every token after it. Run the examples on a CPU without model weights or a GPU.

<a name="interconnects"></a>
## How do GPU interconnects affect token latency?

Choose a transport backend for each network domain in the topology. When the required tiles finish, a collective can issue transfers. Their completion releases dependent work. Hold the model, input and parallelism fixed to see how a change in transport affects queueing, collective completion and token timing.

| Interconnect | Backend | What to inspect |
| --- | --- | --- |
| Default CPU examples | Built-in flow-level discrete-event simulation (DES) | Link contention, queueing and completion feedback |
| Scale-Up Ethernet (SUE) | [SUE-Sim](BACKENDS.md#scale-up-with-sue-sim) | Single-flow receive completion or online stepping that preserves in-flight state across injections |
| Ultra Ethernet (UE) for scale-out | [UE-Sim](BACKENDS.md#scale-out-with-ue-sim) | IPDC segmentation, per-hop queues, serialization, propagation and completion |
| Ultra Ethernet (UE) for scale-out | [Soft-UE](BACKENDS.md#scale-out-with-soft-ue) | How PDC handshakes, send windows, ACKs and backpressure shape progress |

The example below runs on the built-in backend. v0.0.1 includes the external network client. Running the SUE-Sim, UE-Sim or Soft-UE integrations requires separate matching drivers, adapters and dependencies. See [setup and verification](BACKENDS.md).

## Same bytes, different token latency

One synthetic request, two simulated GPUs, **12,160 logical AllReduce bytes** in every run. Change only how many compute tiles are grouped into each communication operation.

![Simulated timeline. Grouping four tiles instead of one reduces the AllReduce count from 84 to 24 and time to first token from 93.97 to 46.05 microseconds.](assets/token-timeline.svg)

Blue bars show AllReduce intervals. Each green hexagon marks one output token. Read all three rows on the same time axis, in microseconds.

| Tiles per group | AllReduce calls | TTFT (µs) | TPOT (µs) | E2E (µs) |
| ---: | ---: | ---: | ---: | ---: |
| 1 | 84 | 93.97 | 61.16 | 277.44 |
| 2 | 44 | 61.98 | 45.16 | 197.47 |
| 4 | 24 | 46.05 | 37.18 | 157.58 |

**Why does grouping help here?** A larger group may have to wait longer for its producers. Once ready, it needs fewer collective launches. On this link the second effect wins. The sum of AllReduce durations falls from 168.97 to 48.97 µs. Link queueing is zero in all three runs. The request finishes 119.86 µs earlier. Overlap and dependencies determine how much of an operation's duration reaches the request.

These are uncalibrated simulation results. The best group size can change with link latency, available buffers and competing traffic.

<a name="start"></a>
## Quick start

On Linux, use CMake 3.16+, Ninja, a C++17 compiler and Python 3.10+ with its standard library. From the extracted source directory, run the following once. No submodule checkout or Python package installation is needed.

```sh
cmake -S . -B build -G Ninja
cmake --build build --parallel 2
ctest --test-dir build --output-on-failure
cmake --install build --prefix "$PWD/stage"
python3 -B -S scripts/run_cpu_examples.py --cli stage/bin/TileSimCLI --out run-01
```

Open `run-01/summary.json` to see the four cases. Times are per-request means in microseconds. TTFT measures time to first token, TPOT the mean interval between subsequent outputs, and E2E the time from arrival to completion.

| Case | What to inspect | TTFT | TPOT | E2E |
| --- | --- | ---: | ---: | ---: |
| Dense · TP2 | Two-way tensor parallelism, 20 AllReduces | 38.00 | 37.18 | 149.53 |
| MoE · 2 requests | Routing, 18 expert gate/up operations, transfers and combine | 70.44 | 50.32 | 171.07 |
| Fixed PD | Decode waits for 16,384 bytes of KV state from the Prefill device | 26.29 | 26.98 | 107.22 |
| Tile · TP2 | 80 tile-level AllReduces plus 4 other AllReduces | 93.97 | 61.16 | 277.44 |

The Tile example is the first row of the plot. Dense uses operator-level releases. MoE and fixed Prefill/Decode disaggregation (PD) exercise different workloads or placements, so their times do not rank the four approaches.

## Five models and two collectives

Use one executable for Qwen2.5-Math-7B, TinyLlama-1.1B, Mistral-7B, Qwen3-32B and Qwen3-30B-A3B, then simulate 16-rank Ring AllGather and AllReduce.

```sh
python3 -B -S tools/validation/verify.py --cli stage/bin/TileSimCLI --out check-01
```

The Qwen3-32B preset targets two RTX PRO 6000 GPUs. The other four target one H100 PCIe. Default workloads are synthetic. Inspect predicted latencies and cost selections, or supply matching measurements to score model and collective performance separately.

[Model presets and scoring](MODELS.md) · [Collective timing](collectives/README.md) · [Optional backends](BACKENDS.md)

<a name="experiment"></a>
## Reproduce the plot

Keep the two-layer model, 16 input tokens, 4 output tokens, tensor parallelism of 2, 100 Gb/s link and 1 µs link latency fixed. In Prefill and Decode, the attention output and feed-forward down projections use 8 × 16 output tiles. Only `communication_group_tiles` changes.

<details>
<summary><strong>Run the three configurations after Quick start</strong></summary>

The command writes new inputs under `run-01/inputs` and results to `group-1`, `group-2` and `group-4`. Use fresh output directories when repeating the experiment.

```sh
python3 -B -S - <<'PY'
import json
import subprocess
import sys
from pathlib import Path

base = Path("run-01/inputs")
cfg = json.loads((base / "tile.json").read_text())
work = json.loads((base / "tile-workload.json").read_text())
print("tiles   calls   bytes    TTFT    TPOT     E2E  (µs)")
for n in (1, 2, 4):
    work["dense_execution"]["gemm_des"]["communication_group_tiles"] = n
    src = base / f"group-{n}-workload.json"
    src.write_text(json.dumps(work))
    cfg["source"]["path"] = str(src.resolve())
    spec = base / f"group-{n}.json"
    spec.write_text(json.dumps(cfg))
    out = Path(f"group-{n}")
    subprocess.run([sys.executable, "-B", "-S", "scripts/run_workload.py",
                    "--cli", "stage/bin/TileSimCLI", "--config", spec, "--out", out],
                   check=True, stdout=subprocess.DEVNULL)
    ops = json.loads((out / "evidence.json").read_text())["evidence"]["resource_operations"]
    ar = [op for op in ops if op["operation_kind"] == "allreduce"]
    row, = json.loads((out / "metrics.json").read_text())["request_metrics"]
    times = [row[k] / 1e6 for k in ("ttft_ps", "tpot_ps", "end_to_end_latency_ps")]
    print(f"{n:5} {len(ar):7} {sum(op['bytes'] for op in ar):7}", *(f"{t:7.2f}" for t in times))
PY
```

The count includes four AllReduces outside the two tiled projections. The byte total counts each logical reduction once. Physical traffic depends on the collective algorithm and topology.

</details>

<a name="trace"></a>
## Follow a request across layers

The engine schedules a batch. Each model call expands into operations and, for selected kernels, tiles. Device work, KV state and communication share one discrete-event timeline. The scheduler can advance only when the required completion events arrive.

| Follow | Inspect in `group-1/` | Question |
| --- | --- | --- |
| **Tile** · compute | `evidence.json` → `evidence.resource_operations` | Which tiles had to finish before this AllReduce could start? |
| **Flow** · transport | `evidence.json` → `evidence.fabric.timeline` | When did each phase start and finish? Did it wait in a queue? |
| **Token** · serving | `runtime.json` → `events`, then `metrics.json` → `request_metrics` | Which output moved, and by how much? |

For a concrete check, choose a tile-level `allreduce`. Decode its `attributes.dependency_fragment_ids` JSON string and look up the producers by `fragment_id`. Match its `operation_id` to the network records' `collective_id`. Follow `request_id` to the `decode_step` events. The first one marks the first output. Raw `_ps` values are picoseconds. Divide by 1,000,000 for microseconds.

**Granularity and timing are separate choices.** A tile describes how much work becomes ready. Analytical cost models estimate service time. Discrete-event simulation (DES) orders releases, resource use, contention and completion. The CPU example uses a flow-level network model. It does not require packet traces or a cycle-accurate simulator.

<details>
<summary><strong>Run one workload and inspect its provenance</strong></summary>

```sh
python3 -B -S scripts/run_workload.py --cli stage/bin/TileSimCLI \
  --config docs/examples/platform_prototype/dense_input.json --out dense-02
```

The configuration points to a workload and a topology. Inspect `intake_report.json` for input and executable hashes, `package/entry_trace.json` for the prepared workload, and `validation.json` for evidence scope. Without Git metadata the source revision is null. Keep the source archive digest with the run.

</details>

<a name="cpp"></a>
## C++ API

Tile2Token is the project name. The package, executable and C++ namespace retain their existing names, `TileSim`, `TileSimCLI` and `TileSim::`. The C++ runner accepts prepared inputs. For full Trace package import and validation, use the CLI.

<details>
<summary><strong>Build a standalone C++ consumer</strong></summary>

Create a directory named `client` in the source root. Save the following as `client/CMakeLists.txt` and `client/main.cpp`.

```cmake
cmake_minimum_required(VERSION 3.16)
project(Example LANGUAGES CXX)
find_package(TileSim 0.0.1 CONFIG REQUIRED)
add_executable(example main.cpp)
target_link_libraries(example PRIVATE TileSim::TileSim)
```

```cpp
#include <TileSim/Simulation.h>
#include <iostream>

int main(int argc, char **argv) {
    if (argc != 3) return 2;
    TileSim::SimulationRequest request;
    request.run_id = "example";
    request.from_subsystem = TileSim::boundary::workload;
    request.to_subsystem = TileSim::boundary::fabric;
    request.trace_path = argv[1];
    request.topology_path = argv[2];
    request.fidelity_policy = "des";
    const auto result = TileSim::Simulator{}.run(request);
    std::cout << result.status << " " << result.error_code << " "
              << result.summary.runtime_event_count << " events" << std::endl;
    return result.status == "failed" ? 1 : 0;
}
```

From the source root, after Quick start, run

```sh
cmake -S client -B client/build -G Ninja -DCMAKE_PREFIX_PATH="$PWD/stage"
cmake --build client/build
client/build/example run-01/dense/package/entry_trace.json run-01/dense/topology.json
```

Expect `partial validation_gaps_open 11 events` for this synthetic workload. The request completes, while calibration evidence remains open. Inspect `status`, `error_code` and `cause` before using results.

To embed the source, replace `find_package` with `add_subdirectory(path/to/TileSim tilesim EXCLUDE_FROM_ALL)` using the actual source path. Both forms link `TileSim::TileSim`. The older `TileSim::TileSimLib` target remains available. Rebuild clients when upgrading this preview.

</details>

---

[Contributing and CPU CI](CONTRIBUTING.md) · [Dependencies](THIRD_PARTY.md) · [Security](SECURITY.md) · [Changes](CHANGELOG.md)

**CPU source preview · 0.0.1**  ·  Includes the simulator, CLI and synthetic examples. Weights, measured traces, external network simulator binaries and optional Cycle RTL are excluded. Code is licensed under [Apache-2.0](LICENSE). The institute marks belong to their respective owners. See [NOTICE](NOTICE).
