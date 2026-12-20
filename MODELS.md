# Model presets and measured comparisons

The five presets pair model structure with execution parameters, runtime policy and topology. Run with a CPU, without a model download. A preset supplies costs and placement. The simulator computes the batch schedule, dependencies and completion events.

## One command for all five models and both collectives

From the unpacked project root after [Quick start](README.md#start), run

```sh
python3 -B -S tools/validation/verify.py --cli stage/bin/TileSimCLI --out check-01
```

Use a new output directory on each run. `check-01/summary.json` identifies the executable and reports separate model and collective results. Each preset uses one synthetic request. The default collective inputs use simultaneous rank arrivals. No fidelity score is assigned to these examples.

| Preset | Target | Default input / output tokens | Parameter basis and scope |
| --- | --- | ---: | --- |
| `qwen25-math-7b` | Qwen2.5-Math-7B-Instruct · H100 PCIe TP1 | 160 / 4 | BF16 phase service curves, execution signatures and host overlap |
| `tinyllama-1.1b` | TinyLlama-1.1B-Chat-v1.0 · H100 PCIe TP1 | 160 / 4 | D64 attention/KV and transferred primitive estimates, short-context variant |
| `mistral-7b` | Mistral 7B reference execution · H100 PCIe TP1 | 128 / 32 | Reference operator response and B1 dispatch for the 128-token configuration |
| `qwen3-32b` | Qwen3-32B · RTX PRO 6000 Blackwell Server Edition TP2 | 256 / 4 | BF16 projected component service curves, parallel plan, token budget and link costs |
| `qwen3-30b-a3b` | Qwen3-30B-A3B · H100 PCIe TP1 | 128 / 16 | Top-8 of 128 experts, grouped GEMM efficiency, fused execution and host delivery |

The public profiles select one frozen configuration per model. TinyLlama and Mistral have different historical shape variants. Changing request lengths or concurrency does not refit the host response. The Qwen3 MoE example generates distinct top-k choices from per-layer inclusion counts. It does not reproduce an individual request's routing history or cross-layer correlations. Profile IDs identify cost sources, not end-to-end hardware certification.

## Change the workload

```sh
python3 -B -S scripts/run_models.py --model qwen3-30b-a3b --requests 2 \
  --prompt-tokens 128 --output-tokens 16 --cli stage/bin/TileSimCLI --out moe-01
```

Requests arrive together. Output length is fixed. The simulator does not generate text or evaluate EOS. Inspect the materialized inputs, per-request metrics, runtime events and cost coverage under the output directory. The summary distinguishes exact, interpolated and portable service selections. A portable selection can still use a scoped kernel-efficiency profile, such as grouped GEMM. TPOT is null for one output token. Check `zero_tpot` for multi-token requests delivered at one timestamp. In particular, a long first-token delivery delay can hide several short decode steps.

## Score a local sealed suite

Use trusted inputs. A sealed suite already contains its execution profiles and trace manifests. No preset is substituted at scoring time. Use identical device, engine, request identity and timing boundaries. Keep measurement labels in separate files.

```sh
python3 -B -S tools/validation/verify.py --only models --cli stage/bin/TileSimCLI \
  --model-suite /path/to/sealed-suite --out measured-01
```

- `CASES.json` maps each unique scenario directory to an object with `model` and `matched_observations` (the number of observation rows).
- Each directory has `config.json` with a unique run ID, a package source and topology path relative to the directory, the topology, the sealed package with its entry trace, and a separate `observed.json` array.
- Each observation contains `request_id` and `ms` with positive `e2e`, `ttft` and `tpot` values. Use null TPOT for a one-token response. Include a distinct `physical_repeat` when a request was measured repeatedly.
- Per-process CPU and virtual-memory defaults are 300 seconds and 4096 MiB. Set `--seconds` and `--memory-mib` for larger runs after checking available resources. A failed or missing case blocks the corresponding model score.

The simulator finishes before the scorer reads observations. It checks the input, topology, executable and request identities, averages physical repeats of each request, then reports signed error, MAPE, worst-case error and the number over 15%. Each scenario-metric cell scores `max(0, 100 - abs(100 × (sum(predicted) / sum(observed) - 1)))`. A model's score is the equal-weight geometric mean of its valid cells. The 85% comparison applies to that score. Inspect `model-scores.json` for individual errors and cancellation. The original private suites, model weights, prompts and timing labels are not included.

For [collective comparisons](collectives/README.md), use `--only collectives --comm-inputs windows.json --comm-observed observed.json` with the same verification command. The completion boundary is a whole collective. These scores are separate from inference latency scores.
