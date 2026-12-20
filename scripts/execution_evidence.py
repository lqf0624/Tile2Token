"""Describe the path that issued work, separately from requested settings."""
from collections import Counter

from runtime_audit import audit_runtime


def cost_coverage(entry, evidence, audit):
    """Observed service choices only. A successfully parsed profile proves no hits."""
    counts = Counter()
    reasons = Counter()
    unique = set()
    for op in evidence.get("resource_operations", []):
        if op.get("resource_kind") != "device" or op.get("state") != "completed":
            continue
        identity = op["operation_id"]
        if identity in unique:
            raise ValueError("duplicate device completion: " + identity)
        unique.add(identity)
        a = op.get("attributes", {})
        selected = a.get("profile_selection") or "unreported"
        family = a.get("kernel_family") or "unreported"
        counts[(a.get("execution_phase", "unknown"), family, selected)] += 1
        if a.get("profile_scope_fallback_reason"):
            reasons[a["profile_scope_fallback_reason"]] += 1
    if evidence.get("device_service_counts"):
        if unique:
            raise ValueError("overlapping device evidence")
        for row in evidence["device_service_counts"]:
            key = row["phase"], row["family"], row["selection"]
            if type(row["count"]) is not int or row["count"] <= 0:
                raise ValueError("invalid service count")
            counts[key] += row["count"]
            if row["reason"]:
                reasons[row["reason"]] += row["count"]
    dense = entry.get("dense_execution", {})
    host = audit["parameters"]
    limits = []
    if not counts:
        limits.append("device_operation_evidence_unavailable")
    if reasons or any(k[-1] not in ("exact", "source_scoped_point", "source_coordinate_point") for k in counts):
        limits.append("non_exact_or_unreported_device_service")
    if any(v.get("status") == "unsupported_by_runtime_config" for v in host.values()):
        limits.append("unused_legacy_host_parameters")
    if host.get("runner_envelope", {}).get("extrapolated"):
        limits.append("runner_outside_training_geometry")
    if dense.get("moe_des"):
        limits.append("expert_routing_requires_separate_validation")
    return dict(scope="observed operations; no independent accuracy verdict",
                limitations=limits, device_completions=sum(counts.values()) if counts else None,
                selections=[dict(phase=k[0], family=k[1], selection=k[2], count=n)
                            for k, n in sorted(counts.items())], fallback_counts=dict(reasons))


def execution_evidence(entry, metrics, runtime, consumption, evidence=None):
    calls = consumption["model_calls"]
    dense = entry.get("dense_execution", {})
    if calls:
        path = "model_calls"
    elif consumption.get("aggregate_batches"):
        path = "aggregate_memory_proxy"
    else:
        path = "no_model_call_evidence"
    if consumption.get("replayed_batch_structure"):
        batches = "supplied_membership"
    elif entry.get("requests") and all(r.get("phase") in ("prefill", "decode")
                                       for r in entry["requests"]):
        batches = "phase_inputs"
    else:
        batches = "engine_selected"
    records = metrics["request_metrics"]
    profiles = {}
    for kind in ("device", "network"):
        counts = Counter((row.get(kind + "_profile"), row.get(kind + "_profile_selection"))
                         for row in records)
        profiles[kind] = [dict(profile=name, selection=selection, requests=count)
                          for (name, selection), count in counts.items()]
    system = metrics.get("system_summary", {})
    host = audit_runtime(entry, metrics, runtime)
    return {
        "schema_version": "tilesim.execution_evidence.v1",
        "path": path, "batch_source": batches,
        "engine": runtime.get("engine_type"),
        "version": runtime.get("engine_semantic_version"),
        "semantic_profile_applied": runtime.get("semantic_profile_applied"),
        "issued_calls_by_phase": dict(Counter(call["phase"] for call in calls)),
        "configured_model": {k: dense[k] for k in
            ("model_id", "model_revision", "model_execution_layout", "prefill_kernel_layout",
             "element_bytes", "layers", "attention_heads", "kv_heads") if k in dense},
        "profile_lineage_by_request": profiles,
        "fabric_records": system.get("fabric_record_count"),
        "resolution": metrics.get("resolution_entries", []),
        "des_contract": metrics.get("des_contract"),
        "runtime": host,
        "cost_coverage": cost_coverage(entry, evidence or {}, host),
        "wait_accounting": "network = collective + noncollective - overlap; backpressure is an alias",
    }
