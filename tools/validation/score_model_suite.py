#!/usr/bin/env python3
"""Score completed sealed predictions. Observations are never read by replay."""
import argparse
from collections import defaultdict
import hashlib
import json
import math
from pathlib import Path
import statistics

METRICS = {"e2e": "end_to_end_latency", "ttft": "ttft", "tpot": "tpot"}


def read(path):
    return json.loads(path.read_text())


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def errors(pairs):
    signed = [100 * (p / y - 1) for p, y in pairs]
    absolute = sorted(map(abs, signed))
    agg = 100 * (sum(p for p, _ in pairs) / sum(y for _, y in pairs) - 1)
    return dict(n=len(pairs), signed_mean_pct=statistics.mean(signed),
                aggregate_bias_pct=agg, fidelity_pct=max(0, 100 - abs(agg)),
                mape_pct=statistics.mean(absolute), max_ape_pct=absolute[-1],
                p95_ape_pct=absolute[math.ceil(.95 * len(pairs)) - 1],
                over_15=sum(v > 15 for v in absolute))


def compare(observations, predictions):
    # Repeated measurements share a simulated request. Average only repeats
    # of that identity before computing per-request diagnostics.
    actual = defaultdict(dict)
    for row in observations:
        repeat = row.get("physical_repeat")
        group = actual[row["request_id"]]
        if repeat in group or (group and (None in group or repeat is None)):
            raise ValueError("duplicate or ambiguous observation identity")
        group[repeat] = row["ms"]
    pred = {r["request_id"]: r for r in predictions}
    if not actual or len(pred) != len(predictions) or actual.keys() != pred.keys():
        raise ValueError("request identity mismatch")
    matched = defaultdict(list)
    details = []
    for rid, repeats in actual.items():
        row = pred[rid]
        if row["status"] != "completed":
            raise ValueError("incomplete request " + rid)
        values = {}
        for key, field in METRICS.items():
            source = [v[key] for v in repeats.values()]
            if key == "tpot" and all(v is None for v in source):
                if row["has_tpot_sample"]:
                    raise ValueError("unexpected TPOT")
                continue
            if not row["has_" + field + "_sample"] or not all(
                    v is not None and math.isfinite(v) and v > 0 for v in source):
                raise ValueError("invalid or missing sample " + rid + "/" + key)
            target = statistics.mean(source)
            estimate = row[field + "_ps"] / 1e9
            if not math.isfinite(estimate) or estimate < 0:
                raise ValueError("invalid prediction")
            matched[key].append((estimate, target))
            values[key] = dict(observed_ms=target, predicted_ms=estimate,
                               signed_pct=100 * (estimate / target - 1))
        details.append(dict(request_id=rid, repeats=len(repeats), metrics=values))
    return {k: errors(v) for k, v in matched.items()}, details


def evaluate(root, out):
    manifest = read(root / "CASES.json")
    groups = defaultdict(list)
    missing = {}
    cases = {}
    binaries = set()
    implementations = set()
    for case, meta in manifest.items():
        src, run = root / case, out / case
        try:
            report = read(run / "intake_report.json")
            if report["status"] != "completed":
                raise ValueError("no successful intake")
            cfg = read(src / "config.json")
            package = src / cfg["source"]["path"]
            if report["source_manifest_sha256"] != sha(package) or report["topology_sha256"] != sha(src / cfg["topology"]):
                raise ValueError("source or topology changed")
            # Some historical inputs declare synthetic lengths; observed.json
            # is external. Keep input provenance and comparison scope distinct.
            if report["source_mode"] not in ("real_trace", "synthetic_trace"):
                raise ValueError("unsupported workload provenance")
            execution = report["execution"]
            if (report["source_kind"] != "package" or
                    report["original_timing_used_as_prediction"] is not False or
                    execution["path"] != "model_calls" or not execution["issued_calls_by_phase"]):
                raise ValueError("no audited model execution or unknown timing policy")
            if (report["entry_sha256"] != sha(run / "package/entry_trace.json") or
                    report["entry_sha256"] != sha(package.parent / "entry_trace.json") or
                    report["source_manifest_sha256"] != sha(run / "package/trace_package.json") or
                    report["topology_sha256"] != sha(run / "topology.json")):
                raise ValueError("replayed input differs from sealed package")
            receipt = read(run / "run")
            if receipt["returncode"] != 0 or receipt["execution_cpu_cores"] != 1:
                raise ValueError("missing single-core execution")
            observed = read(src / "observed.json")
            metrics = read(run / "metrics.json")
            if len(observed) != meta["matched_observations"]:
                raise ValueError("observation count differs from catalogue")
            if metrics["run_id"] != cfg["run_id"] or report["request_count"] != len(metrics["request_metrics"]):
                raise ValueError("run identity or completion count mismatch")
            score, details = compare(observed, metrics["request_metrics"])
            binaries.add(report["cli_sha256"])
            implementations.add(json.dumps(report["implementation_digests"], sort_keys=True))
            groups[meta["model"]].extend(m["fidelity_pct"] for m in score.values())
            cases[case] = dict(model=meta["model"], cli=report["cli_sha256"],
                source_manifest_sha256=sha(package), observation_sha256=sha(src / "observed.json"),
                result_sha256=sha(run / "metrics.json"), input_mode=report["source_mode"],
                sealed_input_id=report["physical_run_id"],
                batch_source=execution["batch_source"], engine=execution["version"],
                calls=execution["issued_calls_by_phase"], resource_evidence=report["resource_evidence"],
                cpu_cores=receipt["execution_cpu_cores"], wall_seconds=receipt["wall_seconds"],
                peak_rss_kib=receipt["peak_rss_kib"], entry_sha256=report["entry_sha256"],
                topology_sha256=report["topology_sha256"],
                metrics=score, requests=details)
        except (OSError, KeyError, TypeError, ValueError) as exc:
            missing[case] = str(exc)
    if len(implementations) > 1:
        raise ValueError("multiple intake implementations in one comparison")
    if len(binaries) > 1:
        raise ValueError("multiple executable digests in one comparison")
    geo = lambda v: 0 if min(v) == 0 else statistics.geometric_mean(v)
    return dict(scope="historical development comparison, no new holdout",
                aggregation="equal weight valid scenario-metric cells within model",
                implementation_digests=json.loads(next(iter(implementations))) if implementations else {},
                planned=len(manifest), completed=len(cases), missing=missing,
                models={model: geo(vals) for model, vals in groups.items()
                        if not any(manifest[c]["model"] == model for c in missing)},
                cases=cases)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", type=Path, required=True)
    parser.add_argument("--runs", type=Path, required=True)
    parser.add_argument("--report", type=Path, required=True)
    args = parser.parse_args()
    result = evaluate(args.root, args.runs)
    with args.report.open("x") as f:
        json.dump(result, f, indent=2, allow_nan=False)
    print(result["completed"], "/", result["planned"], result["models"])
    if result["missing"]:
        raise SystemExit(1)
