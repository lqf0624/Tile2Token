"""Request-arrival replay into the dense DES host; captured timing is evidence only."""
from __future__ import annotations

import copy
import hashlib
import json
import math
import os
from pathlib import Path
import shutil
import tempfile

VERSION = "tilesim.canonical_request_bridge.v1"
FILES = ("entities.jsonl", "timeline.jsonl", "links.jsonl", "static_graphs.jsonl",
         "dynamic_dag.jsonl", "resources.jsonl", "clock_calibration.jsonl", "quality_report.json")
ROLES = ("request", "batch", "iteration", "tile_execution", "kv_cache", "network_flow")
MAX_BYTES = 64 * 1024 * 1024
MAX_REQUEST_TOKENS = 1048576
MAX_DES_EVENTS = 10000000
MAX_EXACT_INT = 2**53 - 1  # Current C++ JSON parser stores numbers as doubles.


class BridgeError(ValueError):
    pass


def require(condition, message):
    if not condition:
        raise BridgeError(message)


def string(value, name):
    require(isinstance(value, str) and bool(value.strip()), f"{name}: nonempty string required")
    return value


def string_array(value, name):
    require(isinstance(value, list), f"{name}: array required")
    for item in value:
        string(item, name)
    require(len(set(value)) == len(value), f"{name}: unique strings required")
    return value


def integer(value, name, minimum=0):
    require(type(value) is int and value >= minimum, f"{name}: integer >= {minimum} required")
    return value


def digest(data):
    return hashlib.sha256(data).hexdigest()


def encode(value):
    return (json.dumps(value, ensure_ascii=False, sort_keys=True, indent=2, allow_nan=False) + "\n").encode()


def no_duplicates(pairs):
    result = {}
    for key, value in pairs:
        require(key not in result, f"duplicate JSON key: {key}")
        result[key] = value
    return result


def decode(data):
    return json.loads(data, object_pairs_hook=no_duplicates,
                      parse_constant=lambda value: (_ for _ in ()).throw(BridgeError(f"invalid number: {value}")))


def read_file(root, name, limit=MAX_BYTES):
    path = root / name
    require(path.resolve().is_relative_to(root.resolve()), f"source path escapes directory: {name}")
    require(path.is_file() and path.stat().st_size <= limit, f"missing or oversized file: {name}")
    data = path.read_bytes()
    require(len(data) <= limit, f"oversized file: {name}")
    return data



def verify_bridge_package_snapshot(package):
    """Verify sealed source payloads before inspecting or executing bridge packages.

    Generic packages remain governed by their existing loader contract. Bridge
    packages additionally promise a preserved source snapshot, so every sealed
    source must be checked, not only the executable entry and semantic artifacts.
    Hash integrity detects accidental/tampered payloads, not source authenticity.
    """
    package = Path(package)
    manifest = decode(read_file(package.parent, package.name, 1024 * 1024))
    reference = manifest.get("upstream_manifest")
    require(isinstance(reference, dict), "package upstream manifest required")
    wrapper_raw = read_file(package.parent, string(reference.get("path"), "upstream path"))
    wrapper_digest = string(reference.get("sha256"), "upstream SHA-256")
    require(digest(wrapper_raw) == wrapper_digest.removeprefix("sha256:"), "upstream manifest digest mismatch")
    producer = manifest.get("producer")
    if not isinstance(producer, dict) or producer.get("name") != "tilesim-canonical-request-bridge":
        return  # Generic upstream bytes are opaque under the package contract.
    try:
        wrapper = decode(wrapper_raw)
    except (json.JSONDecodeError, UnicodeDecodeError) as exc:
        raise BridgeError("invalid sealed bridge snapshot JSON") from exc
    require(isinstance(wrapper, dict) and wrapper.get("schema_version") == VERSION,
            "unsupported sealed bridge snapshot")
    identity = manifest.get("identity", {})
    require(all(wrapper.get(k) == identity.get(k) for k in ("experiment_id", "physical_run_id")),
            "sealed source identity mismatch")
    files = wrapper.get("files")
    require(isinstance(files, list) and files, "sealed source file list required")
    seen = set()
    for item in files:
        require(isinstance(item, dict), "sealed source file record required")
        name = string(item.get("path"), "sealed source path")
        require(name not in seen, "duplicate sealed source path")
        seen.add(name)
        require(digest(read_file(package.parent, name)) == item.get("sha256"),
                f"sealed source digest mismatch: {name}")
    require({"source/trace_manifest.json", "source/timeline.jsonl", "bridge_profile.json",
             "bridge_report.json", "entry_trace.json"} <= seen, "incomplete sealed bridge snapshot")
    original = decode(read_file(package.parent, "source/trace_manifest.json"))
    require(original.get("primary_physical_run_id") == identity.get("physical_run_id") and
            original.get("physical_run_ids") == [identity.get("physical_run_id")] and
            original.get("experiment_id") == identity.get("experiment_id"), "sealed source identity mismatch")
    require(original.get("trace_provenance", {}).get("source_mode") ==
            manifest.get("trace_provenance", {}).get("source_mode"), "sealed source mode mismatch")


def canonical_snapshot(directory):
    raw_manifest = read_file(directory, "trace_manifest.json", 1024 * 1024)
    manifest = decode(raw_manifest)
    require(isinstance(manifest, dict) and manifest.get("type") == "canonical_trace_manifest" and
            manifest.get("schema_version") == "1.0", "unsupported canonical manifest")
    capture_mode = string(manifest.get("gpu_participation_mode"), "gpu_participation_mode")
    require(capture_mode in {"gpu_free", "gpu_assisted_trace", "gpu_in_loop"},
            "unsupported gpu_participation_mode")
    run_ids = manifest.get("physical_run_ids")
    require(isinstance(run_ids, list) and len(run_ids) == 1,
            "one physical run required; partition independent captures before export")
    run = string(run_ids[0], "physical_run_id")
    require(manifest.get("primary_physical_run_id") == run, "primary physical run mismatch")
    experiment = string(manifest.get("experiment_id"), "experiment_id")
    require(manifest.get("layer_status", {}).get("engine") == "complete", "complete engine capture required")
    outputs = manifest.get("outputs")
    require(isinstance(outputs, list), "canonical output digests required")
    hashes = {}
    for item in outputs:
        require(isinstance(item, dict), "invalid output entry")
        name = string(item.get("path"), "output path")
        require(name in FILES and name not in hashes, f"unexpected or duplicate canonical output: {name}")
        hashes[name] = item
    require(set(hashes) == set(FILES), "all canonical outputs must have digests")
    raw = {"trace_manifest.json": raw_manifest}
    datasets = {}
    ids = set()
    for name in FILES:
        data = read_file(directory, name)
        item = hashes[name]
        require(item.get("sha256") == "sha256:" + digest(data), f"digest mismatch: {name}")
        require(type(item.get("size_bytes")) is int and item["size_bytes"] == len(data), f"size mismatch: {name}")
        raw[name] = data
        if not name.endswith(".jsonl"):
            continue
        rows = [decode(line) for line in data.splitlines() if line.strip()]
        require(type(item.get("records")) is int and item["records"] == len(rows), f"record count mismatch: {name}")
        for row in rows:
            require(isinstance(row, dict), f"record must be an object: {name}")
            require(row.get("schema_version") == "1.0", "unsupported canonical record schema")
            require(row.get("physical_run_id") == run and row.get("experiment_id") == experiment,
                    "cross-run or cross-experiment record")
            rid = string(row.get("record_id"), "record_id")
            require(rid not in ids, f"duplicate canonical record: {rid}")
            ids.add(rid)
        datasets[name] = rows
    quality = decode(raw["quality_report.json"])
    require(isinstance(quality, dict) and quality.get("overall_status") in {"complete", "partial"},
            "canonical validation failed")
    require(quality.get("schema_version") == "1.0", "unsupported quality report schema")
    require(isinstance(quality.get("layer_status"), dict) and quality["layer_status"].get("engine") == "complete",
            "quality report must confirm complete engine capture")
    errors = quality.get("errors")
    require(isinstance(errors, list) and all(isinstance(error, str) for error in errors),
            "quality report errors must be an explicit string array")
    require(not errors, "canonical quality report contains errors")
    for field in ("dropped_record_count", "truncated_record_count"):
        require(integer(quality.get(field), "quality report " + field) == 0,
                "lossy or truncated capture requires a new complete window")
    checks = quality.get("validation_checks")
    required_checks = {"canonical_files_exist", "dynamic_dag_acyclic", "manifest_output_integrity",
                       "physical_run_boundaries_valid", "record_schema_valid", "references_resolve", "timeline_sorted"}
    require(isinstance(checks, dict) and required_checks <= set(checks) and
            all(value is True for value in checks.values()), "quality report validation_checks must explicitly pass")
    # Partial non-engine evidence is retained, never represented as full-stack validation.
    return manifest, raw, datasets



def validate_source_provenance(source):
    require(isinstance(source, dict), "explicit source provenance required")
    mode = string(source.get("source_mode"), "source_mode")
    require(mode in {"real_trace", "synthetic_trace", "compatibility_harness_trace"}, "unsupported source mode")
    method = string(source.get("collection_method"), "collection_method")
    level = string(source.get("calibration_level"), "source provenance calibration_level")
    scope = string(source.get("allowed_claim_scope"), "source provenance allowed_claim_scope")
    require(level in {"uncalibrated", "partially_calibrated", "calibrated", "held_out_validated"},
            "unsupported calibration_level")
    require(scope in {"exploratory", "comparative", "calibrated_prediction", "held_out_validation"},
            "unsupported allowed_claim_scope")
    observed = string_array(source.get("observed_fields"), "source provenance observed_fields")
    inferred = string_array(source.get("inferred_fields"), "source provenance inferred_fields")
    require(not set(observed) & set(inferred), "observed_fields and inferred_fields must be disjoint")
    # Same evidence combinations as Trace Hub 1.0 and Core/TracePackageAdapter.cpp.
    if mode == "synthetic_trace":
        require(level == "uncalibrated" and scope == "exploratory",
                "synthetic provenance must remain uncalibrated and exploratory")
    if mode == "compatibility_harness_trace":
        require(level in {"uncalibrated", "partially_calibrated"} and scope in {"exploratory", "comparative"},
                "compatibility provenance cannot make calibrated claims")
    if scope == "held_out_validation":
        require(mode == "real_trace" and level == "held_out_validated",
                "held_out_validation requires held_out_validated real_trace evidence")
    if scope == "calibrated_prediction":
        require(level in {"calibrated", "held_out_validated"}, "calibrated_prediction requires calibrated evidence")
    return mode, method


def validate_runtime_config(runtime):
    require(isinstance(runtime, dict), "runtime_config must be an object")
    # Expose only configuration wired into DenseRuntimeHost. Legacy workload knobs
    # such as FIFO, fragmentation and fixed collectives do not control this host.
    positive = {"kv_capacity_tokens", "max_active_requests", "max_batch_size", "default_tp_degree"}
    runtime_costs = {"runtime_prefill_service_ps", "runtime_decode_service_ps",
                     "runtime_prefill_dispatch_ps", "runtime_decode_dispatch_ps"}
    nonnegative = {"initial_kv_tokens", "prefill_message_size_bytes", "decode_message_size_bytes", "chunked_prefill_tokens", "max_batch_tokens", "swap_capacity_bytes"} | runtime_costs
    numbers = {"kv_admission_watermark"}
    strings = {"batch_scheduler", "pressure_policy"}
    allowed = positive | nonnegative | numbers | strings | {"default_participants", "prefill_decode_separation", "swap_endpoint", "runtime_service_profile_id", "request_boundary_cost"}
    require(set(runtime) <= allowed, "runtime_config fields not supported by dense host: " + ", ".join(sorted(set(runtime) - allowed)))
    required = {"kv_capacity_tokens", "max_active_requests", "max_batch_size", "default_participants",
                "prefill_message_size_bytes", "decode_message_size_bytes"}
    require(required <= set(runtime), "missing required runtime_config field")
    for field, value in runtime.items():
        name = "runtime_config." + field
        if field in positive | nonnegative:
            integer(value, name, 1 if field in positive else 0)
            maximum = (2**31 - 1 if field == "default_tp_degree" else
                       10**12 if field in runtime_costs else
                       MAX_EXACT_INT)
            require(value <= maximum,
                    name + ": exceeds exact supported range")
        elif field in numbers:
            require(type(value) in (int, float) and 0 <= value <= MAX_EXACT_INT and math.isfinite(value),
                    name + ": finite nonnegative number required")
            if field == "kv_admission_watermark":
                require(value > 0, name + ": positive number required")
            if field == "kv_admission_watermark":
                require(value <= 1, name + ": must be in (0, 1]")
        elif field in strings:
            string(value, name)
        elif field == "swap_endpoint":
            require(isinstance(value, str) and (not value or value.strip()), name + ": endpoint string required")
        elif field == "runtime_service_profile_id":
            require(isinstance(value, str), name + ": string required")
        elif field == "request_boundary_cost":
            times = {"ingress_base_ps", "ingress_per_other_request_ps", "delivery_base_ps",
                     "delivery_per_other_request_ps", "first_token_delivery_ps"}
            require(isinstance(value, dict), name + ": expected object")
            schema = value.get("schema_version")
            grouped = schema in ("tilesim.request_boundary_cost.v2", "tilesim.request_boundary_cost.submit_all.v1")
            keys = times | {"schema_version", "profile_id"}
            if grouped:
                keys.add("ingress_batch_limit")
            window = schema == "tilesim.request_boundary_cost.pipeline.v2"
            concurrent = schema == "tilesim.request_boundary_cost.pipeline.v3"
            if concurrent:
                if "first_write_ps" in value:
                    times.add("first_write_ps")
                keys.add("prepare_workers")
                require(integer(value.get("prepare_workers"), name + ".prepare_workers", 1) <= 256,
                        name + ": invalid preparation worker count")
                times.update({"prepare_request_ps", "prepare_token_ps", "handoff_window_ps",
                              "response_member_ps", "write_ps"})
            pipeline = concurrent or window or schema == "tilesim.request_boundary_cost.pipeline.v1"
            if window:
                times.add("handoff_window_ps")
                integer(value.get("handoff_window_ps"), name + ".handoff_window_ps", 1)
            if pipeline:
                times.update({"enqueue_request_ps", "enqueue_token_ps"})
                keys.update(times)
            require(set(value) == keys and (pipeline or grouped or schema == "tilesim.request_boundary_cost.v1"),
                    name + ": unsupported version or fields")
            if pipeline:
                integer(value["enqueue_request_ps"], name + ".enqueue_request_ps", 1)
            if grouped:
                require(integer(value["ingress_batch_limit"], name + ".ingress_batch_limit", 1) <= 10**12,
                        name + ": ingress cohort limit out of range")
                integer(value["ingress_base_ps"], name + ".ingress_base_ps", 1)
            profile_id = string(value["profile_id"], name + ".profile_id")
            require(len(profile_id.encode()) <= 256, name + ": profile_id is too long")
            for key in times:
                require(integer(value[key], name + "." + key, 0) <= 10**12,
                        name + "." + key + ": exceeds supported range")
        elif field == "default_participants":
            require(bool(string_array(value, name)), name + ": nonempty array required")
        else:
            require(type(value) is bool, name + ": boolean required")
    pressure = runtime.get("pressure_policy", "disabled")
    require(pressure in {"disabled", "tilesim.incremental_recompute.v1", "tilesim.priority_recompute.v1", "tilesim.priority_swap.v1"},
            "runtime_config.pressure_policy unsupported")
    if pressure == "tilesim.priority_swap.v1":
        require(runtime.get("default_tp_degree", 1) == 1 and
                bool(runtime.get("swap_endpoint")) and
                runtime["swap_endpoint"] not in runtime["default_participants"] and
                runtime.get("swap_capacity_bytes", 0) >= 16384,
                "runtime_config swap requires one rank, a distinct endpoint and at least one page")
    else:
        require(not runtime.get("swap_endpoint") and runtime.get("swap_capacity_bytes", 0) == 0,
                "runtime_config swap fields require priority_swap policy")
    require(pressure == "disabled" or not runtime.get("prefill_decode_separation", False),
            "runtime_config pressure policy does not support PD")
    require(runtime.get("batch_scheduler", "decode_priority") == "decode_priority",
            "runtime_config.batch_scheduler must be decode_priority for vllm.0.6.semantic.v1")
    require(len(runtime["default_participants"]) == runtime.get("default_tp_degree", 1),
            "runtime_config.default_participants must match default_tp_degree")
    require(runtime.get("initial_kv_tokens", 0) == 0, "runtime_config.initial_kv_tokens must be zero for the dense host")
    require(type(runtime.get("prefill_decode_separation", False)) is bool,
            "runtime_config.prefill_decode_separation must be boolean")
    require(runtime["prefill_message_size_bytes"] == 0 and runtime["decode_message_size_bytes"] == 0,
            "fixed communication costs cannot replace model demands")
    require(not any(runtime.get(field, 0) for field in runtime_costs) or
            bool(runtime.get("runtime_service_profile_id")),
            "runtime_config.runtime_service_profile_id required for nonzero service")



def kernel_calibration_basis(config):
    """Canonical identity shared by correction producers and package validation."""
    fields = ("compute_units", "scalar_tflops", "compute_efficiency", "memory_efficiency",
              "tile_m", "tile_n", "tile_k", "attention_tile_q")
    basis = "portable-kernel-v3:" + ":".join(format(config[k], ".17g") for k in fields)
    saturation = config.get("memory_saturation_blocks", 0)
    if saturation:
        basis += ":memory-saturation:" + str(saturation)
    for key, f in sorted(config.get("kernel_factors", {}).items()):
        basis += ":" + key + ":" + format(f["compute"], ".17g") + ":" + format(f["memory"], ".17g")
    for key, rows in sorted(config.get("gemv_max_rows_by_operation", {}).items()):
        basis += ":gemv:" + key + ":" + str(rows)
    for field, label in (("memory_saturation_blocks_by_family", "family-memory-saturation"),
                         ("launch_overhead_ps_by_family", "family-launch")):
        for key, value in sorted(config.get(field, {}).items()):
            basis += f":{label}:{key}:{value}"
    if config.get("decode_weight_stream") == "independent_columns.v1":
        basis += ":decode-weight-columns-v1"
    return basis


def validate_kernel_profile(config, dense):
    """Validate the optional device profile before publishing an executable package."""
    prefix = "dense_execution.kernel_efficiency"
    require(isinstance(config, dict), prefix + ": object required")
    integers = {"compute_units", "tile_m", "tile_n", "tile_k", "attention_tile_q"}
    required = integers | {"schema_version", "scalar_tflops", "compute_efficiency", "memory_efficiency"}
    optional = {"kernel_factors", "curves", "target_profile_id", "target_peak_tflops",
                "target_memory_GBps", "target_launch_ps", "calibration_basis",
                "memory_saturation_blocks", "gemv_max_rows_by_operation",
                "memory_saturation_blocks_by_family", "launch_overhead_ps_by_family", "decode_weight_stream"}
    if "decode_weight_stream" in config:
        require(config["decode_weight_stream"] == "independent_columns.v1", prefix + ": invalid Decode weight policy")
    require(required <= set(config) <= required | optional, prefix + ": missing or unknown field")
    require(config["schema_version"] == "tilesim.kernel_efficiency.v1", prefix + ": unsupported schema")
    for field in integers:
        require(integer(config[field], prefix + "." + field, 1) <= 1048576, prefix + ": integer range")
    saturation = config.get("memory_saturation_blocks", 0)
    require(type(saturation) is int and 0 <= saturation <= 1048576,
            prefix + ": invalid memory saturation threshold")
    gemv = config.get("gemv_max_rows_by_operation", {})
    require(isinstance(gemv, dict) and set(gemv) <=
            {"norm_qkv", "attention_output", "norm_gate_up", "activation_down", "final_norm_lm_head"},
            prefix + ": unsupported GEMV operation")
    require(all(type(rows) is int and 0 <= rows <= 4 for rows in gemv.values()),
            prefix + ": invalid GEMV threshold")
    def rate(value, limit):
        require(type(value) in (int, float) and 0 < value <= limit and math.isfinite(value),
                prefix + ": invalid finite positive rate")
    rate(config["scalar_tflops"], 1e6)
    for field in ("compute_efficiency", "memory_efficiency"):
        rate(config[field], 1)
    factors = config.get("kernel_factors", {})
    families = {"matmul", "moe_grouped_matmul", "attention_prefill", "attention_decode", "elementwise",
                "attention_splitkv_partial", "attention_splitkv_combine"}
    for field, limit in (("memory_saturation_blocks_by_family", 1048576), ("launch_overhead_ps_by_family", 10**12)):
        scopes = config.get(field, {})
        require(isinstance(scopes, dict) and set(scopes) <= families, prefix + ": unsupported " + field)
        require(all(type(v) is int and 0 < v <= limit for v in scopes.values()), prefix + ": invalid " + field)
    allowed = families | {"attention",
               "embedding", "norm_qkv", "attention_output", "norm_gate_up", "activation_down",
               "final_norm_lm_head", "sampling"}
    require(isinstance(factors, dict) and set(factors) <= allowed, prefix + ": unsupported kernel factor")
    for factor in factors.values():
        require(isinstance(factor, dict) and set(factor) == {"compute", "memory"}, prefix + ": invalid factor")
        rate(factor["compute"], 1)
        rate(factor["memory"], 1)
    curves = config.get("curves", [])
    require(isinstance(curves, list), prefix + ": curves array required")
    for field in ("target_profile_id", "calibration_basis"):
        if field in config:
            require(isinstance(config[field], str), prefix + ": string required for " + field)
    for field in ("target_peak_tflops", "target_memory_GBps", "target_launch_ps"):
        if field in config:
            value = config[field]
            require(type(value) in (int, float) and math.isfinite(value) and value >= 0,
                    prefix + ": invalid target number")
    if "target_launch_ps" in config:
        require(integer(config["target_launch_ps"], prefix + ".target_launch_ps") <= 10**12,
                prefix + ": launch range")
    if curves:
        for field, target in (("target_profile_id", "device_profile_id"),
                              ("target_peak_tflops", "peak_tflops"),
                              ("target_memory_GBps", "memory_bandwidth_GBps"),
                              ("target_launch_ps", "launch_overhead_ps")):
            require(config.get(field) == dense[target], prefix + ": calibration target mismatch: " + field)
        basis = kernel_calibration_basis(config)
        require(config.get("calibration_basis") == basis, prefix + ": calibration basis mismatch")
    intervals = {}
    for curve in curves:
        require(isinstance(curve, dict) and set(curve) == {"key", "source", "points"}, prefix + ": invalid curve")
        key = string(curve["key"], prefix + ".key")
        string(curve["source"], prefix + ".source")
        points = curve["points"]
        require(isinstance(points, list) and points, prefix + ": nonempty points required")
        previous = 0
        for point in points:
            require(isinstance(point, dict) and set(point) == {"size", "service_scale", "reference_service_ps"},
                    prefix + ": invalid curve point")
            size = integer(point["size"], prefix + ".size", 1)
            require(previous < size <= 1048576, prefix + ": increasing bounded curve axis required")
            previous = size
            rate(point["service_scale"], 1e6)
            rate(point["reference_service_ps"], 1e18)
        first, last = points[0]["size"], points[-1]["size"]
        require(all(last < lo or first > hi for lo, hi in intervals.get(key, [])),
                prefix + ": overlapping curve intervals")
        intervals.setdefault(key, []).append((first, last))


def validate_kernel_execution(config, dense):
    prefix = "dense_execution.kernel_execution"
    require(isinstance(config, dict) and set(config) == {"schema_version", "hardware", "operations"} and
            config["schema_version"] == "tilesim.kernel_execution.v1", prefix + ": schema/fields")
    h = config["hardware"]
    limits = {"compute_units": 1048576, "threads_per_unit": 65536, "blocks_per_unit": 64,
              "shared_bytes_per_unit": 1048576, "registers_per_unit": 1048576, "threads_per_block": 1024}
    require(isinstance(h, dict) and set(h) == set(limits) | {"target_profile_id", "matrix_dtype"},
            prefix + ": complete hardware required")
    for key, maximum in limits.items():
        require(integer(h[key], prefix + ".hardware." + key, 1) <= maximum, prefix + ": hardware range")
    require(h["target_profile_id"] == dense["device_profile_id"] and h["matrix_dtype"] in ("bf16", "fp16") and
            h["threads_per_block"] <= h["threads_per_unit"], prefix + ": hardware/dtype mismatch")
    efficiency = dense.get("kernel_efficiency", {})
    require(efficiency.get("compute_units") == h["compute_units"], prefix + ": efficiency/hardware mismatch")
    require("gemm_des" not in dense and "moe_des" not in dense and not dense.get("device_placements"),
            prefix + ": incompatible legacy GEMM, MoE or heterogeneous configuration")
    operations = config["operations"]
    supported = {phase + "/" + op for phase in ("prefill", "decode") for op in
                 ("norm_qkv", "attention_output", "norm_gate_up", "activation_down", "final_norm_lm_head")}
    require(isinstance(operations, dict) and bool(operations) and set(operations) <= supported,
            prefix + ": unsupported selectors")
    for selection in operations.values():
        require(isinstance(selection, dict) and set(selection) == {"view", "strategy"} and
                selection["view"] in ("aggregate", "expanded"), prefix + ": invalid selection")
        s = selection["strategy"]
        sizes = {"tile_m": 4096, "tile_n": 65536, "tile_k": 65536, "threads": 1024,
                 "pipeline_stages": 16, "shared_bytes": 1048576, "registers_per_thread": 255}
        fields = set(sizes) | {"implementation_id", "source", "dtype", "accumulator_dtype", "mapping", "memory_policy"}
        require(isinstance(s, dict) and fields <= set(s) <= fields | {"source_reference", "launch_grid"},
                prefix + ": complete strategy required")
        require(len(string(s["implementation_id"], prefix + ".implementation_id").encode("utf-8")) <= 512 and
                s["source"] in ("declared", "compiler_metadata", "launch_observation") and
                s["dtype"] == h["matrix_dtype"] and s["accumulator_dtype"] == "fp32" and
                s["mapping"] == "output_tile_per_block" and
                s["memory_policy"] in ("reload_operands", "wave_operand_reuse"), prefix + ": unsupported strategy")
        for key, maximum in sizes.items():
            require(integer(s[key], prefix + ".strategy." + key, 0 if key == "shared_bytes" else 1) <= maximum,
                    prefix + ": strategy range")
        require(s["threads"] % 32 == 0 and s["threads"] <= h["threads_per_block"] and
                s["shared_bytes"] <= h["shared_bytes_per_unit"] and
                s["threads"] * s["registers_per_thread"] <= h["registers_per_unit"],
                prefix + ": CTA cannot reside")
        reference = s.get("source_reference", "")
        require(isinstance(reference, str) and len(reference.encode("utf-8")) <= 2048 and
                (s["source"] == "declared" or bool(reference)), prefix + ": metadata reference required")
        grid = s.get("launch_grid", [])
        require(isinstance(grid, list) and (not grid or len(grid) == 3) and
                all(integer(v, prefix + ".grid", 1) <= 1048576 for v in grid) and
                (s["source"] != "launch_observation" or bool(grid)), prefix + ": actual launch grid required")


from .profile_extensions import source_partitions, source_scratch, parallel_plan


def attention_geometry(dense):
    """Projected widths shared by admission, demand and hosted-event preflight."""
    dimension = dense.get("head_dim", dense["hidden_size"] // dense["attention_heads"])
    return dimension, dense["attention_heads"] * dimension, dense["kv_heads"] * dimension


def aggregate_kv_token_bytes(dense, tp):
    mla = dense.get("mla")
    width = (mla["kv_lora_rank"] + mla["qk_rope_head_dim"]) * tp if mla else 2 * attention_geometry(dense)[2]
    return width * dense["layers"] * dense["element_bytes"]


def expert_weight_bytes(moe, rows, columns, element_bytes):
    fp8 = moe.get("fp8_experts")
    if not fp8:
        return rows * columns * element_bytes
    br, bc = fp8["weight_block_rows"], fp8["weight_block_columns"]
    return rows * columns + 4 * ((rows + br - 1) // br) * ((columns + bc - 1) // bc)


def validate_dense_profile(dense, runtime):
    require(isinstance(dense, dict), "dense_execution must be an object")
    strings = {"schema_version", "model_id", "model_revision", "device_profile_id"}
    limits = {"layers": 256, "hidden_size": 65536, "intermediate_size": 262144,
              "attention_heads": MAX_EXACT_INT, "kv_heads": MAX_EXACT_INT, "vocab_size": 1048576,
              "element_bytes": 2, "launch_overhead_ps": 10**12,
              "device_memory_bytes": MAX_EXACT_INT, "kv_capacity_bytes_per_rank": MAX_EXACT_INT}
    rates = {"peak_tflops": 1e6, "memory_bandwidth_GBps": 1e7}
    require(set(dense) - {"kernel_efficiency", "kernel_execution", "attention_des", "decode_dispatch", "gemm_des", "moe_des", "pd_prefill_device", "pd_decode_device", "device_placements", "explicit_rank_execution", "prefill_kernel_layout", "model_execution_layout", "head_dim", "mla", "attention_qk_norm", "tilelang_model_dtype", "tilelang_kernels", "parallel_plan", "tp_allreduce_algorithm"} == strings | set(limits) | set(rates),
            "dense_execution requires all v1 model/device fields and no unknown fields")
    require(dense.get("tp_allreduce_algorithm", "ring") in ("ring", "tree"),
            "tp_allreduce_algorithm must be ring or tree")
    layout = dense.get("prefill_kernel_layout", "aggregate_v1")
    separate_paged_layouts = ("aggregate_rope_paged_kv_v1", "split_block_norm_rope_paged_kv_v1")
    require(layout in ("aggregate_v1", "vllm06_eager_bf16_v1", *separate_paged_layouts),
            "dense_execution.prefill_kernel_layout: unsupported layout")
    model_layout = dense.get("model_execution_layout", "aggregate_v1")
    require(model_layout in ("aggregate_v1", "explicit_kernel_boundaries_v1", "vllm06_explicit_kernel_boundaries_v1"),
            "dense_execution.model_execution_layout: unsupported layout")
    if model_layout != "aggregate_v1":
        require(dense.get("head_dim", 0) and layout not in separate_paged_layouts and
                not ({"moe_des", "mla"} & set(dense)),
                "explicit Dense kernel boundaries require declared head dimensions and one operator owner")
    if "decode_dispatch" in dense:
        spec = dense["decode_dispatch"]
        require(isinstance(spec, dict) and set(spec) == {"schema_version", "backend", "dtype", "source_id", "table_policy",
                "compute_units", "page_tokens", "buffer_capacity_bytes", "window_left", "window_right"},
                "decode_dispatch exact fields required")
        require(spec["schema_version"] == "tilesim.flash_decode_dispatch.v1" and
                spec["backend"] == "vllm_flash_attn_v262_paged16_d128" and spec["dtype"] in ("bf16", "fp16") and
                spec["table_policy"] == "active_extent_v1" and spec["page_tokens"] == 16,
                "unsupported decode_dispatch identity")
        string(spec["source_id"], "decode_dispatch.source_id")
        for field, low, high in (("compute_units", 1, 4096), ("buffer_capacity_bytes", 1, MAX_EXACT_INT),
                                 ("window_left", -1, 1048576), ("window_right", -1, 0)):
            integer(spec[field], "decode_dispatch." + field, low)
            require(spec[field] <= high, "decode_dispatch out of range: " + field)
        efficiency = dense.get("kernel_efficiency")
        require(isinstance(efficiency, dict), "decode_dispatch requires an explicit efficiency profile")
        require(dense.get("head_dim", dense["hidden_size"] // max(1, dense["attention_heads"])) == 128 and
                runtime.get("default_tp_degree", 1) == 1 and
                spec["compute_units"] == efficiency.get("compute_units") and
                not any(dense.get(key) for key in ("attention_des", "attention_window_tokens", "mla", "moe_des",
                    "explicit_rank_execution", "parallel_plan", "pd_prefill_device", "device_placements",
                    "gemm_des", "tilelang_kernels", "kernel_execution")), "decode_dispatch scope unsupported")
    if layout in separate_paged_layouts:
        require(not ({"attention_des", "kernel_execution", "tilelang_kernels"} & set(dense)),
                "separate RoPE/paged KV applies to generated operator Attention")
    for field in strings:
        string(dense[field], "dense_execution." + field)
    require(dense["schema_version"] == "tilesim.dense_execution.v1", "unsupported dense_execution schema")
    for field, maximum in limits.items():
        require(integer(dense[field], "dense_execution." + field, 1) <= maximum,
                "dense_execution." + field + ": exceeds supported range")
    for field, maximum in rates.items():
        value = dense[field]
        require(type(value) in (int, float) and 0 < value <= maximum and math.isfinite(value),
                "dense_execution." + field + ": positive finite rate within supported range required")
    mla = dense.get("mla")
    if "mla" in dense:
        fields = {"q_lora_rank": 0, "kv_lora_rank": 1, "qk_nope_head_dim": 1,
                  "qk_rope_head_dim": 1, "v_head_dim": 1}
        require(isinstance(mla, dict) and set(mla) == set(fields), "mla: complete geometry required")
        for field, minimum in fields.items():
            require(integer(mla[field], "mla." + field, minimum) <= (65536 if field.endswith("_rank") else 4096),
                    "mla: dimension out of range")
        require(not ({"attention_des", "gemm_des", "tilelang_kernels", "kernel_execution"} & set(dense)) and
                dense.get("attention_qk_norm", "none") == "none" and
                dense.get("prefill_kernel_layout", "aggregate_v1") == "aggregate_v1",
                "mla: uses its own projection and attention partition")
    parallel = parallel_plan(dense,runtime,require,integer)
    explicit_ranks = dense.get("explicit_rank_execution", False)
    if "kernel_execution" in dense:
        validate_kernel_execution(dense["kernel_execution"], dense)
    require(type(explicit_ranks) is bool, "explicit_rank_execution must be boolean")
    require(not explicit_ranks or (("moe_des" not in dense or parallel) and "pd_prefill_device" not in dense), "explicit dense ranks cannot combine MoE or PD")
    placements = dense.get("device_placements", {})
    require(isinstance(placements, dict) and len(placements) <= 4096, "device_placements: bounded object required")
    require(not placements or runtime["default_tp_degree"] == 1 or explicit_ranks, "device_placements: multi-rank generated execution requires explicit ranks")
    for device, profile in placements.items():
        string(device, "device placement")
        fields = {"profile_id", "peak_tflops", "memory_bandwidth_GBps", "copy_bandwidth_GBps", "launch_overhead_ps", "device_memory_bytes"}
        require(isinstance(profile, dict) and set(profile) - {"kernel_efficiency"} == fields, "device placement: complete profile required")
        string(profile["profile_id"], "device placement profile_id")
        for name, maximum in (("peak_tflops", 1e6), ("memory_bandwidth_GBps", 1e7), ("copy_bandwidth_GBps", 1e7)):
            value = profile[name]
            require(type(value) in (int, float) and math.isfinite(value) and 0 < value <= maximum, "device placement: invalid rate")
        require(integer(profile["launch_overhead_ps"], "device placement launch", 1) <= 10**12 and integer(profile["device_memory_bytes"], "device placement memory", 1) <= MAX_EXACT_INT, "device placement: invalid capacity or launch")
        if "kernel_efficiency" in profile:
            calibration_target = dict(dense, device_profile_id=profile["profile_id"], peak_tflops=profile["peak_tflops"], memory_bandwidth_GBps=profile["memory_bandwidth_GBps"], launch_overhead_ps=profile["launch_overhead_ps"])
            validate_kernel_profile(profile["kernel_efficiency"], calibration_target)
    if "attention_des" in dense:
        a = dense["attention_des"]
        fields = {"schema_version", "query_tile_tokens", "key_tile_tokens", "buffer_slots", "buffer_capacity_bytes"}
        require(isinstance(a, dict) and set(a) == fields, "dense_execution.attention_des: complete object required")
        require(a["schema_version"] == "tilesim.attention_des.v1", "dense_execution.attention_des: schema")
        for key, maximum in (("query_tile_tokens", 4096), ("key_tile_tokens", 4096),
                             ("buffer_slots", 16), ("buffer_capacity_bytes", MAX_EXACT_INT)):
            require(integer(a[key], "dense_execution.attention_des." + key, 1) <= maximum,
                    "dense_execution.attention_des: unsupported range")
    if "gemm_des" in dense:
        g = dense["gemm_des"]
        fields = {"schema_version", "tile_rows", "tile_columns", "output_buffer_slots", "output_buffer_bytes", "memory_policy"}
        optional = {"tile_k", "input_buffer_slots", "input_buffer_bytes", "communication_group_tiles",
                    "operation_selectors", "cta_wave_slots"}
        require(isinstance(g, dict) and fields <= set(g) and set(g) <= fields | optional,
                "dense_execution.gemm_des: complete object required")
        require(g["schema_version"] == "tilesim.gemm_des.v1" and g["memory_policy"] == "reload_operands",
                "dense_execution.gemm_des: unsupported schema or memory policy")
        if "cta_wave_slots" in g:
            slots = integer(g["cta_wave_slots"], "dense_execution.gemm_des.cta_wave_slots", 1)
            require(slots <= g["output_buffer_slots"] and "tile_k" not in g,
                    "dense_execution.gemm_des: wave slots exceed output slots or unsupported K pipeline")
        if "operation_selectors" in g:
            supported = {phase + "/" + operation for phase in ("prefill", "decode")
                         for operation in ("norm_qkv", "attention_output", "norm_gate_up",
                                           "activation_down", "final_norm_lm_head")}
            selectors = g["operation_selectors"]
            require(isinstance(selectors, list) and bool(selectors) and
                    all(isinstance(selector, str) and selector in supported for selector in selectors) and
                    len(set(selectors)) == len(selectors),
                    "dense_execution.gemm_des: invalid or duplicate operation selector")
        for key, maximum in (("tile_rows", 4096), ("tile_columns", 65536),
                             ("output_buffer_slots", 64), ("output_buffer_bytes", MAX_EXACT_INT)):
            require(integer(g[key], "dense_execution.gemm_des." + key, 1) <= maximum,
                    "dense_execution.gemm_des: unsupported range")
        require(g["tile_rows"] * g["tile_columns"] * (4 if "tile_k" in g else dense["element_bytes"]) * g["output_buffer_slots"] <= g["output_buffer_bytes"],
                "dense_execution.gemm_des: output buffer capacity exceeded")
        require(integer(g.get("communication_group_tiles", 1), "dense_execution.gemm_des.communication_group_tiles", 1)
                <= g["output_buffer_slots"], "dense_execution.gemm_des: communication group exceeds output slots")
        pipeline = {"tile_k", "input_buffer_slots", "input_buffer_bytes"}
        if pipeline & set(g):
            require(pipeline <= set(g), "dense_execution.gemm_des: incomplete K pipeline")
            for key, maximum in (("tile_k", 65536), ("input_buffer_slots", 16), ("input_buffer_bytes", MAX_EXACT_INT)):
                require(integer(g[key], "dense_execution.gemm_des." + key, 1) <= maximum,
                        "dense_execution.gemm_des: unsupported pipeline range")
            require((g["tile_rows"] + g["tile_columns"]) * g["tile_k"] * dense["element_bytes"] *
                    g["input_buffer_slots"] <= g["input_buffer_bytes"],
                    "dense_execution.gemm_des: input buffer capacity exceeded")
    if "moe_des" in dense:
        m = dense["moe_des"]
        fields = {"schema_version", "expert_devices", "top_k", "tile_tokens", "buffer_slots",
                  "buffer_capacity_bytes", "seed", "routing_rule"}
        optional = {"expert_tp_groups", "norm_topk_prob", "execution_strategy",
                    "fused_block_size_m", "fused_chunk_tokens", "fused_call_variants",
                    "dense_ffn_layers", "shared_expert_intermediate_size", "fp8_experts",
                    "expert_dtype", "grouped_gemm_efficiency"}
        require(isinstance(m, dict) and fields <= set(m) and set(m) <= fields | optional,
                "moe_des: complete object required")
        require(m["schema_version"] == "tilesim.moe_des.v1" and
                m["routing_rule"] in ("round_robin_v1", "hotspot_v1", "observed_tokens_v1", "hashed_uniform_v1"), "moe_des: unsupported rule/schema")
        require(isinstance(m["expert_devices"], list) and m["expert_devices"],
                "moe_des: expert placements required")
        fp8 = m.get("fp8_experts")
        if "fp8_experts" in m:
            blocks = {"weight_block_rows", "weight_block_columns", "activation_block_size"}
            require(isinstance(fp8, dict) and set(fp8) == blocks | {"peak_tflops"},
                    "moe_des.fp8_experts: complete block geometry and tensor peak required")
            for key in blocks:
                require(integer(fp8[key], "moe_des.fp8_experts." + key, 1) <= 4096,
                        "moe_des.fp8_experts: invalid block size")
            require(type(fp8["peak_tflops"]) in (int, float) and 0 < fp8["peak_tflops"] <= 1e6,
                    "moe_des.fp8_experts: invalid tensor peak")
        ffn_layers = m.get("dense_ffn_layers", [])
        require(isinstance(ffn_layers, list) and len(ffn_layers) < dense["layers"],
                "moe_des: at least one routed layer required")
        dense_indices = set()
        for row in ffn_layers:
            require(isinstance(row, dict) and set(row) == {"layer", "intermediate_size"},
                    "moe_des: expected layer and intermediate_size")
            layer = integer(row["layer"], "moe_des.dense_ffn_layers.layer")
            width = integer(row["intermediate_size"], "moe_des.dense_ffn_layers.intermediate_size", 1)
            require(layer < dense["layers"] and layer not in dense_indices and width <= 262144,
                    "moe_des: invalid or duplicate Dense FFN layer")
            require(width % runtime["default_tp_degree"] == 0, "moe_des: uneven Dense FFN sharding")
            dense_indices.add(layer)
        shared = integer(m.get("shared_expert_intermediate_size", 0), "moe_des.shared_expert_intermediate_size")
        require(shared <= 262144 and shared % runtime["default_tp_degree"] == 0,
                "moe_des: invalid or uneven shared FFN width")
        for device in m["expert_devices"]:
            string(device, "moe_des.expert_devices")
        if "expert_tp_groups" in m:
            groups = m["expert_tp_groups"]
            require(isinstance(groups, list) and len(groups) == len(m["expert_devices"]), "moe_des: one TP group per expert required")
            for anchor, group in zip(m["expert_devices"], groups):
                require(isinstance(group, list) and 0 < len(group) <= 8, "moe_des: bounded TP group required")
                for rank in group: string(rank, "moe_des.expert_tp_groups rank")
                require(len(set(group)) == len(group) and group[0] == anchor and dense["intermediate_size"] % len(group) == 0,
                        "moe_des: invalid TP placement or indivisible intermediate dimension")
        for key, maximum in (("top_k", len(m["expert_devices"])), ("tile_tokens", 4096),
                             ("buffer_slots", 64), ("buffer_capacity_bytes", MAX_EXACT_INT)):
            require(integer(m[key], "moe_des." + key, 1) <= maximum, "moe_des: unsupported range")
        require(integer(m["seed"], "moe_des.seed") <= 1048576, "moe_des: seed range")
        require(type(m.get("norm_topk_prob", False)) is bool, "moe_des: norm_topk_prob must be boolean")
        strategy = m.get("execution_strategy", "per_expert_tiles_v1")
        require(strategy in ("per_expert_tiles_v1", "vllm06_fused_tp1_v1", "rank_grouped_v1"), "moe_des: execution strategy")
        expert_dtypes = ("fp8",) if fp8 else ("bf16", "fp16")
        require(m.get("expert_dtype", "") in ("", *expert_dtypes), "moe_des: expert dtype does not match precision")
        if "grouped_gemm_efficiency" in m:
            configured = m["grouped_gemm_efficiency"]
            scopes = configured if isinstance(configured, list) else [configured]
            require(0 < len(scopes) <= 64, "moe_des: bounded grouped GEMM range table required")
            dims = {"token_rows", "block_m", "hidden_size", "intermediate_size", "expert_count", "top_k"}
            required = dims | {"profile_id", "device_profile_id", "execution_strategy", "phase", "dtype", "parameters"}
            optional = {"max_token_rows", "sparse_dispatch_reread_fraction"}
            intervals = {}
            for scope in scopes:
                require(isinstance(scope, dict) and required <= set(scope) <= required | optional,
                        "moe_des: complete grouped GEMM scope required")
                for name in dims | ({"max_token_rows"} & set(scope)):
                    require(integer(scope[name], "moe_des.grouped_gemm_efficiency." + name, 1) <= MAX_EXACT_INT,
                            "moe_des: grouped GEMM scope exceeds exact range")
                for name in ("profile_id", "device_profile_id"):
                    string(scope[name], "moe_des.grouped_gemm_efficiency." + name)
                lo, hi = scope["token_rows"], scope.get("max_token_rows", scope["token_rows"])
                require(scope["execution_strategy"] == strategy and strategy != "per_expert_tiles_v1" and
                        scope["dtype"] in expert_dtypes and scope["phase"] in ("prefill", "decode", "mixed") and
                        scope["top_k"] <= scope["expert_count"] and hi >= lo,
                        "moe_des: invalid grouped GEMM scope")
                if "sparse_dispatch_reread_fraction" in scope:
                    fraction = scope["sparse_dispatch_reread_fraction"]
                    require(strategy == "vllm06_fused_tp1_v1" and scope["phase"] == "decode" and
                            scope["dtype"] == "bf16" and hi <= scope["expert_count"] // scope["top_k"] // 4 and
                            type(fraction) in (float, int) and 0 <= fraction <= 1,
                            "moe_des: invalid sparse direct grouped GEMM scope")
                key = tuple(scope[name] for name in ("device_profile_id", "phase", "dtype", "block_m",
                            "hidden_size", "intermediate_size", "expert_count", "top_k"))
                other = intervals.setdefault(key, [])
                require(all(hi < a or b < lo for a, b in other), "moe_des: overlapping grouped GEMM efficiency rows")
                other.append((lo, hi))
                validate_kernel_profile(scope["parameters"], dense)
                require(not scope["parameters"].get("curves"), "moe_des: grouped GEMM scope requires portable parameters")
        require((runtime["default_tp_degree"] == 1 or parallel) and "gemm_des" not in dense,
                "moe_des: single-rank calls without GEMM refinement required")
        fused = strategy == "vllm06_fused_tp1_v1"
        if strategy == "rank_grouped_v1":
            require(all(len(group) == 1 for group in m.get("expert_tp_groups", [])),
                    "moe_des: rank-grouped strategy requires device-local experts")
        require(not runtime.get("prefill_decode_separation", False) or
                (fused and not m.get("expert_tp_groups") and set(m["expert_devices"]) == {dense.get("pd_prefill_device")}),
                "moe_des: PD requires phase-local fused expert replicas")
        variants = m.get("fused_call_variants")
        if fused:
            require(not m.get("expert_tp_groups") and len(set(m["expert_devices"])) == 1,
                    "moe_des: fused strategy requires local experts")
            if variants is None:
                require(integer(m.get("fused_block_size_m"), "moe_des.fused_block_size_m", 1) <= 256 and
                        integer(m.get("fused_chunk_tokens"), "moe_des.fused_chunk_tokens", 1) <= 65536,
                        "moe_des: constant fused variant bounds")
            else:
                require("fused_block_size_m" not in m and "fused_chunk_tokens" not in m and
                        isinstance(variants, dict) and 0 < len(variants) <= 100000,
                        "moe_des: choose exactly one bounded fused variant source")
                for identity, variant in variants.items():
                    string(identity, "moe_des.call identity")
                    require(isinstance(variant, dict) and {"block_size_m", "chunk_tokens"} <= set(variant) and
                            set(variant) <= {"block_size_m", "chunk_tokens", "kernel_variants"}, "moe_des: call variant fields")
                    require(integer(variant["block_size_m"], "moe_des.block_size_m", 1) <= 256 and
                            integer(variant["chunk_tokens"], "moe_des.chunk_tokens", 1) <= 65536, "moe_des: call variant bounds")
                    if "kernel_variants" in variant:
                        kernels = variant["kernel_variants"]
                        expected = {f"layer_{i}::{kind}" for i in range(dense["layers"])
                                    if i not in dense_indices
                                    for kind in ("moe_grouped_gate_up", "moe_grouped_down")}
                        require(isinstance(kernels, dict) and set(kernels) == expected, "moe_des: full kernel identity coverage")
                        for kernel in kernels.values():
                            require(isinstance(kernel, dict) and set(kernel) == {"dtype", "implementation_sha256", "compiled_kernel_sha256", "config"} and
                                    kernel["dtype"] in (("fp8",) if fp8 else ("bf16", "fp16")), "moe_des: kernel identity fields")
                            for key in ("implementation_sha256", "compiled_kernel_sha256"):
                                require(isinstance(kernel[key], str) and len(kernel[key]) == 64 and
                                        all(c in "0123456789abcdef" for c in kernel[key]), "moe_des: kernel digest")
                            config = kernel["config"]
                            required = {"BLOCK_SIZE_M", "BLOCK_SIZE_N", "BLOCK_SIZE_K", "GROUP_SIZE_M", "num_warps", "num_stages"}
                            require(isinstance(config, dict) and required <= set(config) and len(config) <= 64 and
                                    config["BLOCK_SIZE_M"] == variant["block_size_m"], "moe_des: kernel tuning fields")
                            for key,value in config.items():
                                string(key, "moe_des.tuning key")
                                require(len(key) <= 128 and integer(value, "moe_des.tuning", 0 if key == "num_stages" else 1) <= 65536,
                                        "moe_des: kernel tuning bounds")
        else:
            require(not ({"fused_block_size_m", "fused_chunk_tokens", "fused_call_variants"} & set(m)),
                    "moe_des: fused parameters require fused strategy")
        scratch = m["tile_tokens"] * (2 * dense["hidden_size"] + 2 * dense["intermediate_size"]) * dense["element_bytes"] * m["buffer_slots"]
        require(scratch <= m["buffer_capacity_bytes"] and (placements or m["buffer_capacity_bytes"] < dense["device_memory_bytes"]),
                "moe_des: scratch capacity exceeded")
    sources = source_partitions(dense, runtime, require, integer)
    if "kernel_efficiency" in dense:
        validate_kernel_profile(dense["kernel_efficiency"], dense)
    require(dense["element_bytes"] == 2, "dense_execution requires unquantized two-byte elements")
    h, heads, kv_heads = dense["hidden_size"], dense["attention_heads"], dense["kv_heads"]
    if "head_dim" in dense:
        require(integer(dense["head_dim"], "dense_execution.head_dim", 1) <= 4096,
                "dense_execution.head_dim exceeds supported range")
    require(heads <= 65536 and kv_heads <= heads and
            ("head_dim" in dense or h % heads == 0) and heads % kv_heads == 0,
            "dense_execution GQA dimensions must divide evenly")
    norm = dense.get("attention_qk_norm", "none")
    require(norm in ("none", "rmsnorm_per_head_v1", "rmsnorm_full_width_v1"),
            "dense_execution.attention_qk_norm: unsupported reduction")
    require(norm != "rmsnorm_full_width_v1" or
            (heads == kv_heads and runtime.get("default_tp_degree", 1) == 1),
            "dense_execution full-width Q/K norm requires equal heads and TP1")
    dimension, query_width, _ = attention_geometry(dense)
    require(placements or dense["kv_capacity_bytes_per_rank"] < dense["device_memory_bytes"],
            "dense_execution KV budget must be smaller than device memory")
    pd = runtime.get("prefill_decode_separation", False)
    placement = {"pd_prefill_device", "pd_decode_device"} & set(dense)
    parallel_pd = parallel and bool(dense['parallel_plan']['replicas'][0]['stages'][0].get('decode_tp_devices'))
    require(bool(placement) == (pd and not parallel_pd), "dense_execution PD placement/runtime_config policy mismatch")
    require(not parallel or pd == parallel_pd, "parallel PD requires stage decode placements")
    if pd and not parallel_pd:
        require(len(placement) == 2, "dense_execution PD requires both devices")
        for key in placement:
            string(dense[key], "dense_execution." + key)
        require(dense["pd_prefill_device"] != dense["pd_decode_device"] and
                runtime["default_participants"] == [dense["pd_prefill_device"]] and
                runtime["default_tp_degree"] == 1, "dense_execution PD requires distinct single-rank devices")
    tp = runtime.get("default_tp_degree", 1)
    sharded = ("attention_heads", "intermediate_size", "vocab_size") + (() if mla else ("kv_heads",))
    require(all(dense[field] % tp == 0 for field in sharded),
            "dense_execution requires evenly sharded TP dimensions")
    require(dense["kv_capacity_bytes_per_rank"] * tp < 2**64, "dense_execution aggregate KV capacity overflows uint64")
    if "attention_des" in dense:
        a = dense["attention_des"]
        q, k, d = a["query_tile_tokens"], a["key_tile_tokens"], dimension
        scratch = (q * (heads // tp) * d * (dense["element_bytes"] + 4) + a["buffer_slots"] *
                   (2 * k * (kv_heads // tp) * d * dense["element_bytes"] + q * k * (heads // tp) * 4))
        require(scratch <= a["buffer_capacity_bytes"], "dense_execution.attention_des: scratch capacity exceeded")
    # Match the v1 dense backend's untied embeddings and per-rank weight budget.
    k = kv_heads * dimension
    if parallel:
        # Formal C++ execution remains authoritative for topology membership,
        # stage/expert weight placement, simultaneous scratch and physical KV.
        return
    attention_weights = 2 * h * (query_width + k)
    if mla:
        qrank, crank = mla["q_lora_rank"], mla["kv_lora_rank"]
        nope, rope, v = mla["qk_nope_head_dim"], mla["qk_rope_head_dim"], mla["v_head_dim"]
        attention_weights = (h * (crank + rope + qrank) * tp +
                             (qrank or h) * heads * (nope + rope) + crank * heads * (nope + v) + h * heads * v)
    layer_weights = attention_weights + 3 * h * dense["intermediate_size"]
    total_bytes = (layer_weights * dense["layers"] + 2 * h * dense["vocab_size"]) * dense["element_bytes"]
    weight_bytes = (total_bytes + tp - 1) // tp
    if "moe_des" in dense:
        m = dense["moe_des"]
        dense_layers = m.get("dense_ffn_layers", [])
        routed_layers = dense["layers"] - len(dense_layers)
        local_ffn_width = (sum(row["intermediate_size"] for row in dense_layers) +
                           routed_layers * m.get("shared_expert_intermediate_size", 0))
        occupied = {runtime["default_participants"][0]:
                    (attention_weights * dense["layers"] +
                     h*len(m["expert_devices"])*routed_layers + 3*h*local_ffn_width +
                     2*h*dense["vocab_size"]) * dense["element_bytes"] + dense["kv_capacity_bytes_per_rank"]}
        groups = m.get("expert_tp_groups", [[device] for device in m["expert_devices"]])
        for group in groups:
            for device in group:
                shard = dense["intermediate_size"] // len(group)
                b = dense["element_bytes"]
                weights = expert_weight_bytes(m, 2 * shard, h, b) + expert_weight_bytes(m, h, shard, b)
                occupied[device] = occupied.get(device, 0) + weights * routed_layers
        if pd:
            occupied[dense["pd_decode_device"]] = occupied[dense["pd_prefill_device"]]
        model_endpoints = {runtime["default_participants"][0]}
        if pd: model_endpoints.add(dense["pd_decode_device"])
        require(all(value + m["buffer_capacity_bytes"] +
                    (dense.get("attention_des", {}).get("buffer_capacity_bytes", 0) + source_scratch(sources, device, runtime, dense)
                     if device in model_endpoints else 0) <= placements.get(device, {}).get("device_memory_bytes", dense["device_memory_bytes"])
                    for device, value in occupied.items()), "moe_des: per-device capacity exceeded")
    else:
        endpoints = set(runtime["default_participants"])
        if pd:
            endpoints.add(dense["pd_decode_device"])
        scratch = (dense.get("attention_des", {}).get("buffer_capacity_bytes", 0) +
                   dense.get("gemm_des", {}).get("input_buffer_bytes", 0) + dense.get("gemm_des", {}).get("output_buffer_bytes", 0)) if placements else 0
        require(all(weight_bytes + dense["kv_capacity_bytes_per_rank"] + scratch + source_scratch(sources, device, runtime, dense) <= placements.get(device, {}).get("device_memory_bytes", dense["device_memory_bytes"]) for device in endpoints),
                "dense_execution weights, reserved KV and scratch exceed per-device memory")


def validate_profile(profile):
    require(isinstance(profile, dict) and profile.get("schema_version") == VERSION, "unsupported bridge profile")
    require(set(profile) <= {"schema_version", "target", "request_shapes", "request_shapes_source", "prompt_length_policy", "output_count_policy", "runtime_replay_policy"},
            "unknown bridge profile field")
    require(profile.get("output_count_policy") == "final_cumulative_single_sequence",
            "declare final_cumulative_single_sequence output_count_policy; delta/beam outputs are unsupported")
    target = profile.get("target")
    require(isinstance(target, dict), "target profile required")
    require(set(target) - {"runtime_replay", "runtime_interruptions"} == {"engine_type", "engine_semantic_version", "requested_features", "runtime_config", "dense_execution"},
            "target must explicitly specify engine, runtime and dense model; no request/timing overrides")
    engine_profiles = {
        ("vllm", "vllm.0.6.semantic.v1"): {"continuous_batching", "chunked_prefill", "preemption_swap"},
        ("vllm", "vllm.0.5.prefill_budget.v1"): {"continuous_batching", "iteration_token_budget"},
        ("vllm", "vllm.0.6.tilesim_fair.v1"): {"continuous_batching", "iteration_token_budget"},
        ("vllm", "vllm.v1.mixed_batch.v1"): {"continuous_batching", "iteration_token_budget", "chunked_prefill", "mixed_batching"},
        ("vllm", "vllm.v1.running_first_fcfs.v1"): {"continuous_batching", "iteration_token_budget", "chunked_prefill", "mixed_batching"},
        ("vllm", "vllm.v1.tilesim_parallel.v1"): {"continuous_batching", "iteration_token_budget", "chunked_prefill", "mixed_batching", "composed_parallel"},
        ("vllm", "vllm.0.6.tilesim_pd.v1"): {"continuous_batching", "chunked_prefill", "disaggregated_serving"},
        ("sglang", "sglang.0.4.semantic.v1"): {"continuous_batching", "chunked_prefill", "prefix_aware_scheduling"},
        ("tensorrt_llm", "tensorrt_llm.0.12.semantic.v1"): {"inflight_batching", "paged_kv_cache", "capacity_aware_scheduling"},
    }
    for engine,version in (("vllm","vllm.0.6"),("sglang","sglang.0.4"),("tensorrt_llm","tensorrt_llm.0.12")):
        engine_profiles[engine,version+".tilesim_parallel.v1"]={"continuous_batching","chunked_prefill","composed_parallel","disaggregated_serving","prefix_cache","radix_prefix_cache"}
    string(target["engine_type"], "target.engine_type")
    string(target["engine_semantic_version"], "target.engine_semantic_version")
    identity = (target["engine_type"], target["engine_semantic_version"])
    require(identity in engine_profiles, "target engine semantic profile unsupported; capture version is not auto-mapped")
    string_array(target["requested_features"], "requested_features")
    require(set(target["requested_features"]) <= engine_profiles[identity],
            "requested_features unsupported by the dense host")
    validate_runtime_config(target["runtime_config"])
    runtime = target["runtime_config"]
    budget_profile = "iteration_token_budget" in engine_profiles[identity]
    require(bool(runtime.get("max_batch_tokens", 0)) == budget_profile,
            "max_batch_tokens requires a budget profile and a positive token budget")
    if target["engine_semantic_version"] == "vllm.v1.running_first_fcfs.v1":
        require(runtime["max_active_requests"] == runtime["max_batch_size"],
                "running-first FCFS requires one shared request limit")
    if runtime.get("pressure_policy") == "tilesim.incremental_recompute.v1":
        require(budget_profile, "incremental KV requires an online token budget")
    if budget_profile:
        require(not (target.get("runtime_replay") or target.get("runtime_interruptions") or
                     profile.get("runtime_replay_policy")) and
                runtime.get("pressure_policy", "disabled") in {"disabled", "tilesim.incremental_recompute.v1"} and
                not (runtime.get("runtime_prefill_service_ps") or runtime.get("runtime_decode_service_ps")),
                "iteration token budget requires joined dynamic DES")
    if target["runtime_config"].get("pressure_policy") == "tilesim.priority_swap.v1":
        require("preemption_swap" in engine_profiles[identity],
                "swap requires an engine semantic profile declaring preemption_swap")
    require(target["runtime_config"].get("chunked_prefill_tokens", 0) == 0 or
            "chunked_prefill" in target["requested_features"],
            "chunked_prefill_tokens requires chunked_prefill in requested_features")
    require(isinstance(target['dense_execution'],dict), 'dense_execution must be an object')
    parallel = 'parallel_plan' in target['dense_execution']
    require(parallel == target['engine_semantic_version'].endswith('.tilesim_parallel.v1'),
            'parallel plan requires matching versioned engine semantics')
    if parallel:
        require('composed_parallel' in target['requested_features'] and not target.get('runtime_interruptions'),
                'parallel execution requires declared semantics and no unsupported interruptions')
    validate_dense_profile(target["dense_execution"], target["runtime_config"])
    dense = target["dense_execution"]
    requires_vllm06 = (dense.get("prefill_kernel_layout") == "vllm06_eager_bf16_v1" or
                       dense.get("model_execution_layout") == "vllm06_explicit_kernel_boundaries_v1")
    require(not requires_vllm06 or identity in (("vllm", "vllm.0.6.semantic.v1"), ("vllm", "vllm.0.6.tilesim_parallel.v1")),
            "vLLM 0.6 prefill_kernel_layout or model_execution_layout requires vllm.0.6.semantic.v1")
    pd = target["runtime_config"].get("prefill_decode_separation", False)
    require(pd == (target["engine_semantic_version"] == "vllm.0.6.tilesim_pd.v1" or (parallel and bool(target['dense_execution']['parallel_plan']['replicas'][0]['stages'][0].get('decode_tp_devices')))) and
            pd == ("disaggregated_serving" in target["requested_features"]),
            "runtime_config PD requires its explicit platform semantic profile and feature")
    shapes = profile.get("request_shapes", {})
    require(isinstance(shapes, dict), "request_shapes must map native request IDs")
    if shapes:
        string(profile.get("request_shapes_source"), "request_shapes_source")
    for request, shape in shapes.items():
        string(request, "request_shapes ID")
        require(isinstance(shape, dict) and set(shape) <= {"prompt_tokens", "decode_tokens"} and
                "prompt_tokens" in shape, "request shape requires prompt_tokens and optional decode_tokens")
        for key, value in shape.items():
            integer(value, key, 1)
    policy = profile.get("prompt_length_policy", "metadata_only")
    require(policy in {"metadata_only", "singleton_no_prefix_reuse"}, "unsupported prompt length policy")
    replay_policy = profile.get("runtime_replay_policy")
    require(replay_policy in (None, "serial_singleton_batch_starts_no_prefix_reuse"), "unsupported runtime_replay_policy")
    require(replay_policy is None or "runtime_replay" not in target, "runtime_replay has two conflicting sources")
    # Preserve precise field diagnostics before the aggregate byte-budget gate.
    try:
        profile_bytes = encode(profile)
    except (ValueError, TypeError) as error:
        raise BridgeError("profile dense_execution/runtime_config contains a non-finite or non-JSON value") from error
    require(len(profile_bytes) <= MAX_BYTES, "bridge profile exceeds byte budget")
    return copy.deepcopy(target), shapes, policy


def requests_from_timeline(timeline, entities, run, shapes, policy, engine_enqueue_order=False):
    request_entities = {}
    for entity in entities:
        if entity.get("entity_kind") == "request":
            native = string(entity.get("native_id"), "request entity native_id")
            require(native not in request_entities, "duplicate native request entity")
            request_entities[native] = entity["record_id"]
    engine = [r for r in timeline if r.get("layer") == "engine"]
    require(engine, "engine timeline is empty")
    arrivals, finishes, outputs, prefills = {}, {}, {}, {}
    engine_request_ids = set()
    for row in engine:
        attrs = row.get("attributes")
        require(isinstance(attrs, dict), "engine attributes must be an object")
        if attrs.get("request_id") is not None:
            engine_request_ids.add(string(attrs["request_id"], "native request_id"))
        members = attrs.get("request_ids", [])
        require(isinstance(members, list), "request_ids must be an array")
        for member in members:
            engine_request_ids.add(string(member, "native request_id"))
        event = row.get("event_name")
        if event in {"request_received", "request_finished", "request_output_generated"}:
            native = string(attrs.get("request_id"), "native request_id")
            timestamp = integer(row.get("timestamp_ns"), "aligned engine timestamp_ns")
            require(timestamp < 2**64, "timestamp exceeds uint64 range")
            require(row.get("clock_domain") == "host_realtime", "v1 requires one host-realtime clock for request events")
            if event in {"request_received", "request_finished"}:
                dest = arrivals if event == "request_received" else finishes
                require(native not in dest, f"duplicate {event}: {native}")
                dest[native] = row
            elif attrs.get("finished") is True:
                require(native not in outputs, f"ambiguous final output: {native}")
                outputs[native] = row
        elif event == "scheduler_prefill_batch_start":
            members = attrs.get("request_ids")
            require(isinstance(members, list) and members and all(isinstance(x, str) and x for x in members)
                    and len(set(members)) == len(members), "prefill requires unique native request IDs")
            for native in members:
                prefills.setdefault(native, []).append(row)
    require(arrivals and set(arrivals) == set(finishes) == set(outputs),
            "incomplete request capture: arrivals, finishes and final outputs must match")
    require(set(arrivals) <= set(request_entities), "request lifecycle is missing canonical request entities")
    require(engine_request_ids == set(arrivals), "engine references an unobserved request lifecycle")
    require(set(shapes) <= set(arrivals), "request_shapes contains unknown request IDs")
    origin = min(r["timestamp_ns"] for r in arrivals.values())
    records = []
    for native, arrival in arrivals.items():
        final, finish = outputs[native], finishes[native]
        require(arrival["timestamp_ns"] <= final["timestamp_ns"] <= finish["timestamp_ns"],
                f"non-monotonic request lifecycle: {native}")
        decode_tokens = integer(final["attributes"].get("output_token_count"), "final output_token_count", 1)
        token_ids = final["attributes"].get("token_ids")
        if token_ids is not None:
            require(isinstance(token_ids, list) and len(token_ids) == decode_tokens, "final token count mismatch")
        shape = shapes.get(native)
        evidence = [arrival["record_id"], final["record_id"], finish["record_id"]]
        if shape:
            prompt = shape["prompt_tokens"]
            require("decode_tokens" not in shape or shape["decode_tokens"] == decode_tokens,
                    f"declared output length conflicts with captured final output: {native}")
            length_source = "explicit_workload_metadata"
        else:
            require(policy == "singleton_no_prefix_reuse", f"REQUEST_SHAPE_REQUIRED: {native}")
            candidates = prefills.get(native, [])
            require(len(candidates) == 1 and candidates[0]["attributes"]["request_ids"] == [native],
                    f"REQUEST_SHAPE_REQUIRED: {native}; batched/chunked prefill needs per-request workload metadata")
            candidate = candidates[0]
            prefill_time = integer(candidate.get("timestamp_ns"), "prefill timestamp_ns")
            require(candidate.get("clock_domain") == "host_realtime" and
                    arrival["timestamp_ns"] <= prefill_time <= final["timestamp_ns"], "prefill clock/order mismatch")
            require(integer(candidate["attributes"].get("batch_size"), "batch_size", 1) == 1, "singleton prefill batch size mismatch")
            prompt = integer(candidate["attributes"].get("num_prompt_tokens"), "singleton prefill tokens", 1)
            evidence.append(candidate["record_id"])
            length_source = "derived_singleton_prefill_scheduled_tokens_no_prefix_reuse"
        elapsed = (arrival["timestamp_ns"] - origin) * 1000
        require(elapsed <= MAX_EXACT_INT, "request arrival exceeds exact C++ JSON integer range")
        require(max(prompt, decode_tokens) <= MAX_REQUEST_TOKENS, "request lengths exceed dense host limit of 1048576 tokens")
        priority = integer(arrival["attributes"].get("priority_class", 0), "request priority_class", -(2**31))
        require(priority <= 2**31 - 1, "request priority_class exceeds signed 32-bit range")
        attributes = arrival["attributes"]
        require(not ({"tenant_id", "business_group"} & set(attributes)),
                "request grouping alias requires explicit business_group_id mapping")
        group = attributes.get("business_group_id")
        require("business_group_id" not in attributes or
                (isinstance(group, str) and bool(group.strip())),
                "request business_group_id must be a nonempty string")
        canonical_id = request_entities[native]
        enqueue = (integer(attributes.get("engine_enqueue_sequence"), "request_received.engine_enqueue_sequence")
                   if engine_enqueue_order else None)
        records.append({"request_id": canonical_id, "native_request_id": native,
                        "physical_run_id": run, "arrival_time_ps": elapsed,
                        "prompt_tokens": prompt, "decode_tokens": decode_tokens,
                        "priority_class": priority,
                        **({"business_group_id": group, "business_group_source": "request_received.business_group_id"} if group is not None else {}),
                        "priority_source": "request_received.priority_class" if "priority_class" in arrival["attributes"] else "default_zero",
                        "prompt_length_source": length_source, "source_record_ids": evidence,
                        **({"engine_enqueue_sequence": enqueue} if engine_enqueue_order else {}),
                        "observed_arrival_timestamp_ns": arrival["timestamp_ns"],
                        "observed_finish_timestamp_ns": finish["timestamp_ns"],
                        "observed_output_timestamp_ns": final["timestamp_ns"]})
    if engine_enqueue_order:
        ordered = sorted(records, key=lambda r: r["engine_enqueue_sequence"])
        require(all(a["engine_enqueue_sequence"] < b["engine_enqueue_sequence"] and
                    a["arrival_time_ps"] <= b["arrival_time_ps"] for a, b in zip(ordered, ordered[1:])),
                "engine enqueue sequence must be unique and agree with engine timestamps")
        require(all(r["priority_class"] == 0 for r in ordered), "running-first FCFS requires zero priority")
        return origin, ordered
    return origin, sorted(records, key=lambda r: (r["arrival_time_ps"], r["native_request_id"]))




def validate_dense_demand_bounds(target, requests):
    # Conservative per-call envelope, using the demand formulas in DenseModelExecution.cpp.
    # Independent largest batch components may overestimate an actual schedule; no timing is predicted.
    p, runtime = target["dense_execution"], target["runtime_config"]
    tp, h, f, b = runtime.get("default_tp_degree", 1), p["hidden_size"], p["intermediate_size"], p["element_bytes"]
    _, q, k = attention_geometry(p)
    vocab = p["vocab_size"]
    chunk = 0 if "runtime_replay" in target else runtime.get("chunked_prefill_tokens", 0)
    if runtime.get("max_batch_tokens"):
        chunk = min(chunk or runtime["max_batch_tokens"], runtime["max_batch_tokens"])
    windows = []
    for request in requests:
        prompt, output = request["prompt_tokens"], request["decode_tokens"]
        n = min(chunk, prompt) if chunk else prompt
        context = prompt + output - 1
        pairs = max(n * prompt - n * (n - 1) // 2, context if output > 1 else 0)
        windows.append((n, pairs, context, 1))
        needed = context * aggregate_kv_token_bytes(p, tp)
        page = 16384 * tp
        require(((needed + page - 1) // page) * page <= MAX_EXACT_INT,
                "dense demand bound exceeds exact KV byte count")
    batch = min(len(windows), runtime["max_batch_size"], runtime["max_active_requests"])
    tokens, pairs, context, sampled = (sum(sorted((w[i] for w in windows), reverse=True)[:batch]) for i in range(4))
    def check(name, numerator, denominator=1):
        require(numerator <= MAX_EXACT_INT * denominator,
                "dense demand bound exceeds exact count: " + name + "; reduce model, window or batch size")
    check("shape_tokens", tokens)
    demands = {
        "embedding_flops": (tokens * h, 1),
        "embedding_bytes": (tokens * h * b, tp),
        "norm_qkv_flops": (2 * tokens * h * (q + 2 * k) + 5 * tokens * h * tp, tp),
        "norm_qkv_bytes": ((h * (q + 2 * k) + tokens * (h * tp + q + 2 * k if "head_dim" in p else 2 * h * tp + 2 * k)) * b, tp),
        "attention_flops": (pairs * (4 * q + 5 * p["attention_heads"]), tp),
        "attention_bytes": ((2 * context * k + 2 * tokens * q) * b, tp),
        "attention_output_flops": (2 * tokens * h * q, tp),
        "attention_output_bytes": ((h * q + tokens * (q + h * tp if "head_dim" in p else 2 * h * tp)) * b, tp),
        "norm_gate_up_flops": (4 * tokens * h * f + 5 * tokens * h * tp, tp),
        "norm_gate_up_bytes": ((2 * h * f + tokens * (2 * h * tp + 2 * f)) * b, tp),
        "activation_down_flops": (2 * tokens * h * f + 8 * tokens * f, tp),
        "activation_down_bytes": ((h * f + tokens * (2 * f + h * tp)) * b, tp),
        "lm_head_flops": (2 * sampled * h * vocab + 5 * sampled * h * tp, tp),
        "lm_head_bytes": ((h * vocab + sampled * (h * tp + vocab)) * b, tp),
        "sampling_flops": (5 * sampled * vocab, 1),
        "sampling_bytes": (2 * sampled * vocab * b, 1),
    }
    moe = p.get("moe_des")
    if moe:
        local_width = max([moe.get("shared_expert_intermediate_size", 0)] +
                          [layer["intermediate_size"] for layer in moe.get("dense_ffn_layers", [])])
        experts = len(moe["expert_devices"])
        top_k = moe["top_k"]
        demands.update(
            moe_router_flops=(2 * tokens * h * experts + 5 * tokens * (h + experts) +
                              (3 * tokens * top_k if moe.get("norm_topk_prob") else 0), 1),
            moe_router_bytes=((h * experts + tokens * (2 * h + experts)) * b, 1),
            local_ffn_flops=(4 * tokens * h * local_width + 5 * tokens * h * tp, tp),
            local_ffn_bytes=((2 * h * local_width + tokens * (2 * h * tp + 2 * local_width)) * b, tp))
    if p.get("attention_qk_norm", "none") != "none":
        for name, width in (("q", q), ("k", k)):
            demands[name + "_norm_flops"] = (5 * tokens * width, tp)
            demands[name + "_norm_bytes"] = (2 * tokens * width * b, tp)
    if tp > 1:
        demands.update(allreduce_bytes=(tokens * h * b, 1), logits_gather_bytes=(sampled * vocab * b, 1))
    for name, (numerator, denominator) in demands.items():
        check(name, numerator, denominator)


def derive_singleton_runtime_replay(timeline, requests, source_id):
    # Explicit opt-in for serial singleton engine iterations. Never allocate a
    # batch-wide prompt count among multiple requests or reuse measured durations.
    native = {r["native_request_id"]: r for r in requests}
    progress = {key: [0, 0] for key in native}
    calls = []
    last_time = -1
    for row in timeline:
        event = row.get("event_name")
        if row.get("layer") != "engine" or event not in ("scheduler_prefill_batch_start", "scheduler_decode_batch_start"):
            continue
        attrs = row.get("attributes", {})
        ids = attrs.get("request_ids")
        require(isinstance(ids, list) and len(ids) == 1 and isinstance(ids[0], str) and ids[0] in native and
                type(attrs.get("batch_size")) is int and attrs["batch_size"] == 1,
                "runtime_replay singleton policy requires one known member per batch")
        require(row.get("clock_domain") == "host_realtime", "runtime_replay requires one host clock")
        timestamp = integer(row.get("timestamp_ns"), "runtime_replay.timestamp_ns")
        require(timestamp > last_time, "runtime_replay ambiguous or unordered batch start timestamps")
        last_time = timestamp
        key = ids[0]
        shape, state = native[key], progress[key]
        prefill = event == "scheduler_prefill_batch_start"
        if prefill:
            count = integer(attrs.get("num_prompt_tokens"), "runtime_replay.num_prompt_tokens", 1)
            begin, end = state[0], state[0] + count
            state[0] = end
            if end == shape["prompt_tokens"]:
                state[1] = 1
        else:
            require(integer(attrs.get("num_generated_tokens"), "runtime_replay.num_generated_tokens", 1) == 1,
                    "runtime_replay singleton decode requires exactly one generated token")
            begin, end = state[1], state[1] + 1
            state[1] = end
        record_id = row["record_id"]
        calls.append({"call_id": record_id + "::model_call", "batch_id": record_id + "::batch",
                      "iteration_id": record_id + "::iteration", "phase": "prefill" if prefill else "decode",
                      "members": [{"request_id": shape["request_id"], "token_begin": begin, "token_end": end}]})
    return {"schema_version": "tilesim.runtime_replay.v1", "source_id": source_id, "calls": calls}


def validate_runtime_replay(program, requests, target):
    prefix = "runtime_replay"
    require(isinstance(program, dict) and set(program) == {"schema_version", "source_id", "calls"}, prefix + ": complete object required")
    require(program["schema_version"] == "tilesim.runtime_replay.v1", prefix + ": unsupported schema")
    string(program["source_id"], prefix + ".source_id")
    calls = program["calls"]
    require(isinstance(calls, list) and 0 < len(calls) <= 100000, prefix + ": bounded nonempty calls required")
    shapes = {r["request_id"]: r for r in requests}
    progress = {key: [0, 0] for key in shapes}
    counts = {key: 0 for key in shapes}
    identities = {key: set() for key in ("call_id", "batch_id", "iteration_id")}
    active = set()
    runtime, dense = target["runtime_config"], target["dense_execution"]
    tp = runtime.get("default_tp_degree", 1)
    bytes_per_token = aggregate_kv_token_bytes(dense, tp)
    page = 16384 * tp
    capacity = min(runtime["kv_capacity_tokens"], dense["kv_capacity_bytes_per_rank"] * tp // bytes_per_token)
    numerator, denominator = float(runtime.get("kv_admission_watermark", 1)).as_integer_ratio()
    admission_limit = capacity * numerator // denominator
    reservations = {}
    for key, request in shapes.items():
        needed = (request["prompt_tokens"] + request["decode_tokens"] - 1) * bytes_per_token
        rounded = ((needed + page - 1) // page) * page
        reservations[key] = (rounded + bytes_per_token - 1) // bytes_per_token
    reserved = 0
    holding_kv = set()
    # Detailed interruption schema validation follows in validate_dense_workload.
    raw_interruptions = target.get("runtime_interruptions", [])
    interruptions = {(item.get("request_id"), item.get("after_output_tokens")): item.get("cache_policy")
                     for item in raw_interruptions
                     if isinstance(item, dict) and isinstance(item.get("request_id"), str) and
                     type(item.get("after_output_tokens")) is int} if isinstance(raw_interruptions, list) else {}
    for call in calls:
        require(isinstance(call, dict) and set(call) == {"call_id", "batch_id", "iteration_id", "phase", "members"},
                prefix + ": invalid call fields")
        for key, seen in identities.items():
            identity = string(call[key], prefix + "." + key)
            require(identity not in seen, prefix + ": duplicate " + key)
            seen.add(identity)
        require(call["phase"] in ("prefill", "decode"), prefix + ": unsupported phase")
        members = call["members"]
        require(isinstance(members, list) and 0 < len(members) <= min(target["runtime_config"]["max_batch_size"],
                                                                 target["runtime_config"]["max_active_requests"]),
                prefix + ": invalid batch size")
        seen = set()
        for member in members:
            require(isinstance(member, dict) and set(member) == {"request_id", "token_begin", "token_end"},
                    prefix + ": invalid member fields")
            identity = string(member["request_id"], prefix + ".request_id")
            require(identity in shapes and identity not in seen, prefix + ": unknown or repeated request")
            seen.add(identity)
            active.add(identity)
            if identity not in holding_kv:
                holding_kv.add(identity)
                reserved += reservations[identity]
            require(len(active) <= runtime["max_active_requests"],
                    prefix + ": replay active request limit exceeded")
            require(reserved <= admission_limit, prefix + ": replay KV admission limit exceeded")
            begin = integer(member["token_begin"], prefix + ".token_begin")
            end = integer(member["token_end"], prefix + ".token_end", 1)
            require(begin < end <= MAX_REQUEST_TOKENS, prefix + ": invalid token interval")
            shape, state = shapes[identity], progress[identity]
            require(state[1] < shape["decode_tokens"], prefix + ": request already completed")
            if call["phase"] == "prefill":
                require(begin == state[0] and end <= shape["prompt_tokens"] and state[1] == 0,
                        prefix + ": prefill interval does not match request progress")
                if begin or end < shape["prompt_tokens"]:
                    require("chunked_prefill" in target["requested_features"], prefix + ": chunked_prefill must be declared")
                state[0] = end
                if end == shape["prompt_tokens"]:
                    state[1] = 1
            else:
                require(state[0] == shape["prompt_tokens"] and begin == state[1] and end == begin + 1 and
                        end <= shape["decode_tokens"], prefix + ": decode interval does not match request progress")
                state[1] = end
            counts[identity] += 1
        # All members must fit at admission, before any member completes this call.
        for key in seen:
            complete = progress[key][1] == shapes[key]["decode_tokens"]
            policy = interruptions.get((key, progress[key][1]))
            if complete or policy is not None:
                active.remove(key)
                if complete or policy == "recompute":
                    holding_kv.remove(key)
                    reserved -= reservations[key]
    require(all(progress[key] == [r["prompt_tokens"], r["decode_tokens"]] for key, r in shapes.items()),
            prefix + ": incomplete request coverage")
    return counts


def validate_dense_workload(target, requests):
    # Static hosted-DES preflight; topology and dynamic resource outcomes remain runtime checks.
    runtime, dense = target["runtime_config"], target["dense_execution"]
    tp, layers = runtime.get("default_tp_degree", 1), dense["layers"]
    sources = source_partitions(dense, runtime, require, integer)
    demands_per_call = (4 * layers + 3) * tp * (tp - 1)
    layout = dense.get("prefill_kernel_layout")
    explicit_layout = dense.get("model_execution_layout", "aggregate_v1") != "aggregate_v1"
    split_kv = "decode_dispatch" in dense
    host_dispatch = bool(runtime.get("runtime_prefill_dispatch_ps") or runtime.get("runtime_decode_dispatch_ps"))
    legacy_prefill_stages = 5 if layout == "vllm06_eager_bf16_v1" else 0
    base_stages = 7 + (2 if dense.get("attention_qk_norm", "none") != "none" else 0)
    if layout in ("aggregate_rope_paged_kv_v1", "split_block_norm_rope_paged_kv_v1"):
        require(not sources, "separate RoPE/paged KV conflicts with explicit source partitions")
        base_stages += 2
    if layout == "split_block_norm_rope_paged_kv_v1":
        base_stages += 2

    def kernel_stages(prefill):
        return base_stages + (5 if explicit_layout else legacy_prefill_stages if prefill else 0) + (split_kv and not prefill)
    def events_per_call(prefill):
        service = bool(runtime.get("runtime_prefill_service_ps" if prefill else
                                   "runtime_decode_service_ps", 0))
        base = 2 * (kernel_stages(prefill) * layers + 6) + 1 + service + 2 * demands_per_call + 2 * explicit_layout + host_dispatch
        return 2 * base if split_kv else base
    replay = target.get("runtime_replay")
    if runtime.get("pressure_policy", "disabled") != "disabled":
        require(replay is None and not target.get("runtime_interruptions") and "moe_des" not in dense,
                "pressure policy does not support recorded batches, explicit interruptions or MoE")
    if replay is not None:
        validate_runtime_replay(replay, requests, target)
    event_bound = len(requests) * (7 if runtime.get("prefill_decode_separation", False) else 1)
    def blocks(n, tile):
        return 1 + (n - 1) // tile
    def add_window(rows, context, prefill, sampled):
        nonlocal event_bound
        extra = 0
        rank_local_extra = 0
        for source in sources:
            if source['phase'] == ('prefill' if prefill else 'decode'):
                # Includes generated resource/completion and optional collective
                # slice events; actual consumed alternatives are checked by DES.
                extra += 10 * tp * len(source['instances']) * source['operations']
        for selector, selection in dense.get("kernel_execution", {}).get("operations", {}).items():
            phase, op = selector.split("/")
            if op == "final_norm_lm_head" and not sampled:
                continue

            if selection["view"] != "expanded" or phase != ("prefill" if prefill else "decode"):
                continue
            m, n = rows, dense["hidden_size"]
            if op == "norm_qkv":
                n = (attention_geometry(dense)[1] + 2 * attention_geometry(dense)[2]) // tp
            elif op == "norm_gate_up":
                n = 2 * dense["intermediate_size"] // tp
            elif op == "final_norm_lm_head":
                m, n = 1, dense["vocab_size"] // tp
            s = selection["strategy"]
            pieces = blocks(m, s["tile_m"]) * blocks(n, s["tile_n"])
            repeats = 1 if op == "final_norm_lm_head" else layers
            extra += repeats * pieces
            rank_local_extra += repeats * pieces
        if "mla" in dense:
            mla_stages = (10 if dense["mla"]["q_lora_rank"] else 9) * layers
            extra += mla_stages
            rank_local_extra += mla_stages
        if "moe_des" in dense:
            m = dense["moe_des"]
            ranks = max((len(group) for group in m.get("expert_tp_groups", [])), default=1)
            routed_layers = layers - len(m.get("dense_ffn_layers", []))
            if m.get("execution_strategy") == "vllm06_fused_tp1_v1":
                extra += 12 * routed_layers
            elif m.get("execution_strategy") == "rank_grouped_v1":
                extra += 6 * routed_layers * min(len(set(m["expert_devices"])), rows * m["top_k"])
            else:
                assignments = rows * m["top_k"]
                tiles = min(assignments, blocks(assignments, m["tile_tokens"]) +
                            min(assignments, len(m["expert_devices"])))
                extra += (5*ranks + 5 + 2*ranks*(ranks-1)) * routed_layers * tiles
            if m.get("shared_expert_intermediate_size", 0):
                shared_stages = 4 if prefill and legacy_prefill_stages else 3
                extra += routed_layers * (shared_stages + (1 + 2 * tp * (tp - 1) if tp > 1 else 0))
                rank_local_extra += routed_layers * shared_stages
        if "attention_des" in dense:
            a = dense["attention_des"]
            extra += layers * blocks(rows, a["query_tile_tokens"]) * (2 + 4 * blocks(context, a["key_tile_tokens"]))
            rank_local_extra += layers * blocks(rows, a["query_tile_tokens"]) * (2 + 4 * blocks(context, a["key_tile_tokens"]))
        if "gemm_des" in dense:
            g = dense["gemm_des"]
            h, f = dense["hidden_size"], dense["intermediate_size"]
            qkv = (attention_geometry(dense)[1] + 2 * attention_geometry(dense)[2]) // tp
            operators = (("norm_qkv", rows, qkv, h, layers, False),
                         ("attention_output", rows, h, attention_geometry(dense)[1] // tp, layers, True),
                         ("norm_gate_up", rows, 2 * f // tp, h, layers, False),
                         ("activation_down", rows, h, f // tp, layers, True),
                         ("final_norm_lm_head", 1, dense["vocab_size"] // tp, h, 1, False))
            for operation, m, n, k, repeats, reduce in operators:
                if operation == "final_norm_lm_head" and not sampled:
                    continue
                selector = ("prefill/" if prefill else "decode/") + operation
                if g.get("operation_selectors") and selector not in g["operation_selectors"]:
                    continue
                pieces = blocks(m, g["tile_rows"]) * blocks(n, g["tile_columns"])
                stages = 2 * blocks(k, g["tile_k"]) + 1 if "tile_k" in g else 1
                extra += repeats * (pieces * stages + 1)
                rank_local_extra += repeats * (pieces * stages + 1)
                if reduce and tp > 1:
                    extra += repeats * pieces * (1 + 2 * tp * (tp - 1))
        event_bound += events_per_call(prefill) + 2 * extra
        if dense.get("explicit_rank_execution", False):
            event_bound += 2 * (tp - 1) * (kernel_stages(prefill) * layers + 6 + rank_local_extra)
        require(event_bound <= MAX_DES_EVENTS, "dense host event budget exceeds 10000000; reduce workload or TP/model dimensions")
    if replay is not None:
        prompts = {r["request_id"]: r["prompt_tokens"] for r in requests}
        for call in replay["calls"]:
            for member in call["members"]:
                identity = member["request_id"]
                begin, end = member["token_begin"], member["token_end"]
                prefill = call["phase"] == "prefill"
                add_window(end - begin, end if prefill else prompts[identity] + begin, prefill,
                           not prefill or end == prompts[identity])
    else:
        mixed = target["engine_semantic_version"] in (
            "vllm.v1.mixed_batch.v1", "vllm.v1.running_first_fcfs.v1", "vllm.v1.tilesim_parallel.v1")
        configured_chunk = runtime.get("chunked_prefill_tokens", 0)
        token_budget = runtime.get("max_batch_tokens", 0)
        if mixed and token_budget:
            largest_member = max(min(r["prompt_tokens"], configured_chunk or r["prompt_tokens"]) for r in requests)
            peers = min(len(requests), runtime["max_active_requests"], runtime["max_batch_size"]) - 1
            token_budget = max(1, token_budget - peers * largest_member)
        for request in requests:
            prompt, output = request["prompt_tokens"], request["decode_tokens"]
            chunk = min(prompt, configured_chunk or prompt, token_budget or prompt)
            for begin in range(0, prompt, chunk):
                rows = min(chunk, prompt - begin)
                add_window(rows, begin + rows, True, begin + rows == prompt)
            for generated in range(1, output):
                add_window(1, prompt + generated, False, True)
    pressure = runtime.get("pressure_policy", "disabled")
    if pressure != "disabled":
        output_bound = sum(r["decode_tokens"] for r in requests)
        require(output_bound <= MAX_DES_EVENTS, "pressure output event budget exceeded")
        bpt = aggregate_kv_token_bytes(dense, tp)
        capacity = min(runtime["kv_capacity_tokens"], dense["kv_capacity_bytes_per_rank"] * tp // bpt)
        limit = math.floor(capacity * runtime.get("kv_admission_watermark", 1))
        page = 16384 * tp
        reservations = [(((r["prompt_tokens"] + r["decode_tokens"] - 1) * bpt + page - 1) // page * page + bpt - 1) // bpt for r in requests]
        if sum(reservations) > limit:
            levels = {}
            for request in requests:
                levels.setdefault(request.get("priority_class", 0), []).append(request)
            higher_admissions = 0
            for priority in sorted(levels, reverse=True):
                evictions = min(output_bound, higher_admissions)
                level_admissions = 0
                for request in levels[priority]:
                    request_evictions = evictions if request["decode_tokens"] > 1 else 0
                    level_admissions = min(output_bound, level_admissions + 1 + request_evictions)
                    if pressure == "tilesim.priority_swap.v1":
                        event_bound += 10 * request_evictions
                    else:
                        context = request["prompt_tokens"] + request["decode_tokens"] - 1
                        for _ in range(request_evictions):
                            event_bound += 4
                            add_window(context, context, True, False)
                higher_admissions = min(output_bound, higher_admissions + level_admissions)
        require(event_bound <= MAX_DES_EVENTS, "pressure event budget exceeded")
    interruptions = target.get("runtime_interruptions", [])
    require(isinstance(interruptions, list) and len(interruptions) <= 100000,
            "runtime_interruptions: bounded list required")
    require(not interruptions or not runtime.get("prefill_decode_separation", False),
            "runtime_interruptions: PD combination unsupported")
    shapes = {r["request_id"]: r for r in requests}
    seen = set()
    for item in interruptions:
        fields = {"request_id", "after_output_tokens", "resume_delay_ps", "cache_policy"}
        require(isinstance(item, dict) and set(item) in (fields, fields | {"rank_failover"}),
                "runtime_interruptions: complete explicit fields required")
        identity = string(item["request_id"], "runtime_interruptions.request_id")
        count = integer(item["after_output_tokens"], "runtime_interruptions.after_output_tokens", 1)
        delay = integer(item["resume_delay_ps"], "runtime_interruptions.resume_delay_ps")
        require(identity in shapes and count < shapes[identity]["decode_tokens"] and delay <= MAX_EXACT_INT and
                item["cache_policy"] in ("retain", "recompute") and (identity, count) not in seen,
                "runtime_interruptions: invalid request, checkpoint, policy or duplicate")
        if "rank_failover" in item:
            f = item["rank_failover"]
            require(isinstance(f, dict) and set(f) == {
                "failed_device", "standby_device", "detection_ps", "ready_after_ps",
                "retry_backoff_ps", "timeout_ps", "weights_preloaded", "max_attempts"},
                "rank_failover: complete explicit fields required")
            require(len(interruptions) == 1 and
                    item["cache_policy"] == "recompute" and delay > 0 and f["weights_preloaded"] is True,
                    "rank_failover: one interruption, hot spare and charged recompute required")
            for peer in requests:
                if peer["request_id"] == identity:
                    continue
                context = peer["prompt_tokens"] + count - 1
                require(peer["decode_tokens"] > count and context <= MAX_REQUEST_TOKENS,
                        "rank_failover: shared output boundary required")
                event_bound += 4
                add_window(context, context, True, False)
            require(string(f["failed_device"], "failed_device") != string(f["standby_device"], "standby_device"),
                    "rank_failover: standby must be distinct")
            for key in ("detection_ps", "ready_after_ps", "retry_backoff_ps", "timeout_ps"):
                require(integer(f[key], key, int(key != "ready_after_ps")) <= MAX_EXACT_INT,
                        "rank_failover: time exceeds supported range")
            require(integer(f["max_attempts"], "max_attempts", 1) <= 256, "rank_failover: attempt budget")
            event_bound += 2 + f["max_attempts"]
        seen.add((identity, count))
        context = shapes[identity]["prompt_tokens"] + count - 1
        require(context <= MAX_REQUEST_TOKENS, "runtime_interruptions: context exceeds supported range")
        event_bound += 4
        if item["cache_policy"] == "recompute":
            add_window(context, context, True, False)
    require(event_bound <= MAX_DES_EVENTS, "runtime_interruptions: event budget exceeded")
    validate_dense_demand_bounds(target, requests)


def observed_moe_assignments(timeline, requests, dense):
    """Explicit per-token router observations; no inference from Kernel names or timings."""
    m = dense["moe_des"]
    native = {r["native_request_id"]: r for r in requests}
    result = {}
    seen = set()
    dense_layers = {row["layer"] for row in m.get("dense_ffn_layers", [])}
    routed = {layer: index for index, layer in enumerate(
        layer for layer in range(dense["layers"]) if layer not in dense_layers)}
    for key, r in native.items():
        count = len(routed) * (r["prompt_tokens"] + r["decode_tokens"] - 1) * m["top_k"]
        require(count <= 4000000, "moe observations: assignment budget exceeded")
        result[key] = [None] * count
    for row in timeline:
        if row.get("event_name") != "moe_router_assignments":
            continue
        attrs = row.get("attributes", {})
        require(isinstance(attrs, dict) and set(attrs) == {"request_id", "layer_index", "token_positions", "expert_ids", "routing_schema"} and
                attrs["routing_schema"] == "tilesim.moe.observed_tokens.v1",
                "moe observations: explicit versioned token coordinates required")
        key = attrs["request_id"]
        require(isinstance(key, str) and key in native, "moe observations: unknown request")
        layer = integer(attrs["layer_index"], "moe observations.layer")
        span = native[key]["prompt_tokens"] + native[key]["decode_tokens"] - 1
        positions, experts = attrs["token_positions"], attrs["expert_ids"]
        require(layer in routed and isinstance(positions, list) and positions and
                isinstance(experts, list) and len(experts) == len(positions), "moe observations: invalid layer or rows")
        for position, choices in zip(positions, experts):
            position = integer(position, "moe observations.position")
            require(position < span and (key, layer, position) not in seen,
                    "moe observations: duplicate or out-of-range token")
            require(isinstance(choices, list) and len(choices) == m["top_k"], "moe observations: top-k mismatch")
            for expert in choices:
                require(integer(expert, "moe observations.expert") < len(m["expert_devices"]), "moe observations: unknown expert")
            require(len(set(choices)) == len(choices), "moe observations: duplicate expert")
            seen.add((key, layer, position))
            offset = (routed[layer] * span + position) * m["top_k"]
            result[key][offset:offset + m["top_k"]] = choices
    require(all(all(v is not None for v in values) for values in result.values()),
            "moe observations: incomplete token/layer coverage")
    return {native[key]["request_id"]: values for key, values in result.items()}


def export_package(canonical_dir, profile, output_dir):
    canonical_dir, output_dir = Path(canonical_dir), Path(output_dir)
    require(not output_dir.exists(), "output already exists; use a new directory")
    manifest, raw, datasets = canonical_snapshot(canonical_dir)
    target, shapes, policy = validate_profile(profile)
    source = manifest.get("trace_provenance")
    mode, method = validate_source_provenance(source)
    run = manifest["primary_physical_run_id"]
    engine_enqueue_order = target["engine_semantic_version"] == "vllm.v1.running_first_fcfs.v1"
    origin, requests = requests_from_timeline(datasets["timeline.jsonl"], datasets["entities.jsonl"], run,
                                              shapes, policy, engine_enqueue_order)
    if profile.get("runtime_replay_policy"):
        target["runtime_replay"] = derive_singleton_runtime_replay(datasets["timeline.jsonl"], requests,
            run + ":timeline_sha256:" + digest(raw["timeline.jsonl"]))
    validate_dense_workload(target, requests)
    identity = {"experiment_id": manifest["experiment_id"], "physical_run_id": run}
    config_bytes = encode(profile)
    package_id = "canonical-request-" + digest(raw["trace_manifest.json"] + config_bytes)[:32]
    notes = [("Request arrivals and normalized batch structure drive the explicit target model; captured device/network timings are evidence only." if "runtime_replay" in target else
              "Request-arrival replay with explicit target model; captured batches and device/network timings are evidence only."),
             "Capture engine version is not the target semantic profile; no claim of source-hardware equivalence.",
             "Prompt lengths inferred from singleton scheduled tokens assume no prefix reuse; otherwise supply original request metadata.",
             "Source provenance: " + json.dumps(source, ensure_ascii=False, sort_keys=True),
             "Time origin (host_realtime ns): " + str(origin)]
    if engine_enqueue_order:
        notes.append("request_received engine timestamps and engine_enqueue_sequence determine FIFO order; timing starts at the engine boundary.")
    if "runtime_replay" in target:
        notes.append("Explicit normalized batch/iteration structure replay; source=" + target["runtime_replay"]["source_id"] +
                     "; resource timing is predicted, not imported. Supplied structure is not inferred from unvalidated Kernel observations.")
        if profile.get("runtime_replay_policy"):
            notes.append("Batch/iteration/model-call IDs derived from canonical batch-start record IDs; singleton token intervals reconstructed from declared no-prefix serial semantics. Captured start times determine order only.")
    if target["runtime_config"].get("pressure_policy", "disabled") != "disabled":
        notes.append("Explicit target pressure/swap policy intervention; not an observed source scheduler policy. Request priority comes from request_received.priority_class, defaulting to zero only when absent.")
    if target.get("runtime_interruptions"):
        notes.append("Explicit target boundary-preemption intervention with retained or recomputed KV; not an observed source scheduler policy.")
    provenance = {"source_mode": mode, "calibration_level": "uncalibrated", "allowed_claim_scope": "exploratory",
                  "source_id": package_id, "generation_path": method + " -> " + VERSION,
                  "upstream_tooling": "Trace Hub canonical 1.0 -> " + VERSION,
                  "capture_or_generation_time": "host_realtime_ns:" + str(origin), "notes": notes}
    entry = copy.deepcopy(target)
    entry.update({"trace_name": package_id, "mode": "replay", "trace_provenance": {**provenance, "trace_kind": "s0_workload"},
                  "requests": [{"request_id": r["request_id"], "model_id": target["dense_execution"]["model_id"],
                                "arrival_time_ps": r["arrival_time_ps"], "prompt_tokens": r["prompt_tokens"],
                                "decode_tokens": r["decode_tokens"], "priority_class": r["priority_class"],
                                **({"business_group_id": r["business_group_id"]} if "business_group_id" in r else {})} for r in requests]})
    if "moe_des" in target["dense_execution"]:
        observed = target["dense_execution"]["moe_des"]["routing_rule"] == "observed_tokens_v1"
        assignments = observed_moe_assignments(datasets["timeline.jsonl"], requests, target["dense_execution"]) if observed else {}
        entry["trace_provenance"]["notes"].append(
            "Expert assignments replay explicit versioned source token/layer records; source mode is preserved and routing records do not calibrate timing." if observed else
            "Expert assignments are generated after router completion by an explicit target workload rule; not captured routing or calibrated MoE timing.")
        for request in entry["requests"]:
            request["moe_routing_mode"] = "offline_observed" if observed else "online_deferred"
            if observed:
                request["observed_expert_assignments"] = assignments[request["request_id"]]
    payloads = {"entry_trace.json": encode(entry), "bridge_profile.json": config_bytes}
    if "runtime_replay" in target:
        payloads["runtime_replay.json"] = encode(target["runtime_replay"])
    for name, data in raw.items():
        payloads["source/" + name] = data
    timeline = datasets["timeline.jsonl"]
    selections = {
        "request": requests,
        "batch": [r for r in timeline if r.get("layer") == "engine" and str(r.get("event_name", "")).startswith("scheduler_")],
        "iteration": [r for r in timeline if r.get("layer") == "engine" and str(r.get("event_name", "")).startswith("worker_")],
        "tile_execution": [],  # No validated Tile-partition adapter in this request-only bridge.
        # Generic compiler/runtime/hardware observations remain in the sealed source datasets.
        "kv_cache": [r for r in timeline if r.get("layer") == "engine" and r.get("attributes", {}).get("layer") == "kv_cache"],
        "network_flow": [r for r in timeline if r.get("layer") == "network"],
    }
    for role in ROLES:
        replay_projection = role == "batch" and "runtime_replay" in target
        semantic = {"schema_version": VERSION, "semantic_role": role, **identity,
            "usage": ("request_input_and_evidence" if role == "request" else
                      "batch_structure_input_and_evidence" if replay_projection else "evidence_only"),
            "status": "available" if selections[role] or replay_projection else "not_observed",
            "records": selections[role], "source_datasets": ["source/" + name for name in FILES]}
        if replay_projection:
            semantic["execution_projection"] = target["runtime_replay"]
        payloads[f"semantic/{role}.json"] = encode(semantic)
    report = {"schema_version": VERSION, **identity, "package_id": package_id,
              "execution_mode": "recorded_batch_structure_replay" if "runtime_replay" in target else "request_arrival_replay", "gpu_participation_mode": "gpu_free",
              "capture_gpu_participation_mode": manifest["gpu_participation_mode"],
              "source_workload": manifest.get("workload"), "target_model_id": target["dense_execution"]["model_id"],
              "source_mode": mode, "source_provenance": copy.deepcopy(source), "source_time_origin_ns": origin, "request_count": len(requests),
              "claim_scope": "exploratory", "source_digests": {k: digest(v) for k, v in raw.items()},
              "profile_sha256": digest(config_bytes), "limitations": notes,
              "nonexecuted_request_entity_ids": sorted(r["record_id"] for r in datasets["entities.jsonl"]
                  if r.get("entity_kind") == "request" and r["record_id"] not in {q["request_id"] for q in requests}),
              "semantic_record_counts": {role: len(selections[role]) for role in ROLES},
              "consumption_plan": {
                  "request": {"input_use": "consumed", "fields": ["request_id", "arrival_time_ps", "prompt_tokens", "decode_tokens", "priority_class", "business_group_id (when supplied)"] +
                                  (["engine_enqueue_sequence"] if engine_enqueue_order else []),
                              "source_record_ids": sorted({event for r in requests for event in r["source_record_ids"]}),
                              "derived_fields": ["relative_arrival_time_ps", "canonical_request_id"] +
                                  (["prompt_tokens_no_prefix_singleton"] if any(r["prompt_length_source"].startswith("derived_") for r in requests) else [])},
                  "batch": {"input_use": "consumed_structure" if "runtime_replay" in target else "sealed_only",
                            "generated": "record_ids/token_windows by declared singleton rule" if profile.get("runtime_replay_policy") else "target runtime decisions"},
                  "iteration": {"input_use": "sealed_only", "generated": "target calls or batch replay projection; source durations unused"},
                  "tile_execution": {"input_use": "not_observed", "generated": "target model execution with declared source partitions" if target["dense_execution"].get("tilelang_kernels") else "target model execution; no compiler-plan conversion"},
                  "kv_cache": {"input_use": "sealed_only", "generated": "target KV semantics; captured block counters are not physical pages"},
                  "network_flow": {"input_use": "sealed_only" if selections["network_flow"] else "not_observed",
                                   "generated": "target parallel and collective demands; simulated path and completion"}},
              "mechanism_scope": {"trace_completion": "request facts plus explicitly modeled missing layers",
                                  "trace_synthesis": "existing generator; not invoked for these real requests",
                                  "cross_model_device_reuse": "explicit target request-semantic replay only; no generic low-layer reuse or timing transfer"}}
    payloads["bridge_report.json"] = encode(report)
    # The upstream wrapper seals every source dataset and bridge profile. Its contents are
    # independently checkable; package v1alpha1 only validates its file hash itself.
    payloads["upstream_manifest.json"] = encode({"schema_version": VERSION, **identity,
        "files": [{"path": name, "sha256": digest(data)} for name, data in sorted(payloads.items())]})
    package = {"schema_version": "tilesim.trace_package.v1alpha1", "package_id": package_id,
               "producer": {"name": "tilesim-canonical-request-bridge", "version": "2"}, "identity": identity,
               "trace_provenance": {**provenance, "trace_kind": "trace_package"},
               "upstream_manifest": {"path": "upstream_manifest.json", "sha256": digest(payloads["upstream_manifest.json"])},
               "entry_trace": {"boundary": "S0", "trace_kind": "s0_workload", "path": "entry_trace.json", "sha256": digest(payloads["entry_trace.json"])},
               "artifacts": [{"semantic_role": role, "path": f"semantic/{role}.json", "sha256": digest(payloads[f"semantic/{role}.json"])} for role in ROLES]}
    payloads["trace_package.json"] = encode(package)
    require(all(len(data) <= MAX_BYTES for data in payloads.values()), "output exceeds package file limit")
    output_dir.parent.mkdir(parents=True, exist_ok=True)
    staging = Path(tempfile.mkdtemp(prefix=".tilesim-bridge-", dir=output_dir.parent))
    try:
        for name, data in payloads.items():
            path = staging / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(data)
        require(not output_dir.exists(), "output appeared during export")
        os.rename(staging, output_dir)
    finally:
        if staging.exists():
            shutil.rmtree(staging)
    return output_dir / "trace_package.json"
