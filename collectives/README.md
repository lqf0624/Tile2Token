# Calibrated Ring collectives

From the source root, run two **synthetic** CPU probes. The GPU service and proxy
parameters are frozen. All 16 ranks enter at zero. The probes check the event
graph and the selected costs. They do not measure hardware accuracy.

```sh
python3 -B -S collectives/run.py --cli stage/bin/TileSimCLI --out comm-run
```

Inspect `comm-run/summary.json` for the completion times, bytes, exact profile
hits and CLI and profile hashes. The first window of each signature also saves
its generated partition, driver, metrics and detailed event evidence in
`probe-<id>/`. Use a new output directory each time.

| Default signature | Operation | Network completions | Modeled bytes | Exact GPU primitive hits |
| --- | --- | ---: | ---: | ---: |
| 129280-8 | AllGather | 1,920 | 31,027,200 | 2,048 |
| 114688-1 | AllReduce | 480 | 6,881,280 | 496 |

## What the solver consumes

The scenario models the collective boundary of DeepSeek-V3.1-Base on four
nodes with four GH200 GPUs each. A single placeholder request drives the
partition. No model weights or measured kernel completion times are loaded.
The partition generator builds producer dependencies, ring transfers and
terminal receives. The GPU primitive costs come from fitted Clariden NPKit
processing times in [ATLAHS](https://github.com/spcl/atlahs). The
[profiles](profiles.json) include the source identifiers, topology and
cost points. Keep the driver metadata unchanged for exact cost lookup.
Its one-token shape and dtype serve as lookup keys for the partition driver.

Signatures use logical bytes per rank and the number of channels.

| Operation | Supported signatures | Protocol | Timing rules |
| --- | --- | --- | --- |
| AllGather | 129280-8, 113120-7 | Simple | 15 ring steps per channel |
| AllGather | 96960-8, 80800-7 | LL | 15 ring steps per channel |
| AllReduce | 114688-1 | LL | 15 ReduceScatter and 15 AllGather steps |

AllGather uses the frozen per-protocol, eight-bin inter-node service
distribution estimated on a separate set of 127 development windows.
The runner sorts IDs by a seeded digest within each shape and assigns
service quantiles before simulation. Keep the same IDs and full population
to reproduce assignments. Subsetting can change a window's assigned bin.
GPU processing overlaps across channel lanes. AllReduce uses distinct
reduction and copy costs, single-channel LL wire expansion and no added
proxy service. The AllGather profiles use logical transfer bytes. Byte
totals therefore need the protocol and operation as context.

## Replay and score your own compatible measurements

Convert each call to one row in a JSON array. Use unique, nonnegative
integer IDs. Supply 16 rank entry offsets ordered by rank in integer
picoseconds, relative to the first rank entering the call. The earliest
offset must be zero. Align clocks before conversion. Here is a synthetic
example for the input format.

```json
[
  {"id": 1, "shape": "114688-1", "entries_ps": [0, 0, 0, 0, 1000, 1000, 1000, 1000, 2000, 2000, 2000, 2000, 3000, 3000, 3000, 3000]}
]
```

For prediction only, omit `--observed`. For scoring, use a separate JSON
object mapping each decimal ID string to the positive integer duration
from **earliest rank entry to latest rank completion** in picoseconds.

```sh
python3 -B -S collectives/run.py --cli stage/bin/TileSimCLI \
  --inputs inputs.json --observed observed.json --out comm-comparison
```

Only arrivals are supplied to the schedule generator. The CLI simulates
remaining work and completion through the DES. The runner saves
`predictions.json` before reading observations. Match the rank placement,
ring order, channels, protocol, size and hardware to interpret the score.
Each signature reports both window MAPE and the historical fidelity
`100 × max(0, 1 − |mean(prediction) / mean(observation) − 1|)`.
The report takes the geometric mean across supplied signatures within
each operation, with a target of 85%. A subset only scores that subset.
The historical evaluation used 889 AllGather windows across all four
signatures and 184 AllReduce windows. Original inputs and observations
are excluded. The comparison evaluates **whole collective** completion.
Individual tile events are generated from the schedule.

The local label file stays with the evaluator. The output directory may
contain derived timing data and should be reviewed before sharing.
