"""Audit observed execution markers, never infer a CPU cost by fitting latency."""


def audit_runtime(entry, metrics, runtime):
    config = entry.get("runtime_config", entry.get("policy", {}))
    fields = {}
    for name in ("runtime_cpu_batch_member_ps", "runtime_prefill_cpu_layer_ps",
                 "runtime_decode_cpu_layer_ps"):
        if name in config:
            fields[name] = dict(configured_ps=config[name], hits=0, service_ps=0,
                                status="unsupported_by_runtime_config")
    calls = {}
    requests = {row["request_id"]: {"arrival_ps": row["arrival_time_ps"]}
                for row in metrics.get("request_metrics", []) if "arrival_time_ps" in row}
    for event in runtime.get("events", []):
        key = event.get("model_execution_call_id")
        kind = event.get("kind")
        now = event.get("event_time_ps")
        detail = event.get("detail", "")
        if not detail.startswith("dense_execution.v1;"):
            continue
        markers = {}
        for item in detail.split(";"):
            name, _, value = item.partition("=")
            if name.endswith("_ps") and value.isascii() and value.isdigit() and len(value) <= 20:
                markers[name] = int(value)
        request = requests.get(event.get("request_id"))
        if kind == "arrival" and request is not None and "ingress_ps" in markers:
            request["engine_arrival_ps"] = now + markers["ingress_ps"]
            if "frontend_ready_ps" in markers:
                ready = markers["frontend_ready_ps"]
                prepared = ready + markers.get("prepare_wait_ps", 0) + markers.get("prepare_service_ps", 0)
                if "prepare_service_ps" in markers:
                    request.update(prepare_wait_ps=markers["prepare_wait_ps"],
                                   prepare_service_ps=markers["prepare_service_ps"],
                                   prepared_ps=prepared,
                                   input_ready_ps=prepared+markers["enqueue_wait_ps"]+markers["enqueue_service_ps"])
                if (ready < now or prepared + markers["enqueue_wait_ps"] + markers["enqueue_service_ps"]
                        + markers.get("handoff_wait_ps", 0) != request["engine_arrival_ps"]):
                    raise ValueError("inconsistent ingress timeline")
                if "handoff_wait_ps" in markers:
                    request["handoff_wait_ps"] = markers["handoff_wait_ps"]
                    request["input_ready_ps"] = request["engine_arrival_ps"] - markers["handoff_wait_ps"]
                for k in ("frontend_ready_ps", "enqueue_wait_ps", "enqueue_service_ps"):
                    request[k] = markers[k]
        if kind == "admit" and request is not None:
            if "engine_entry_ps" in markers:
                request["engine_arrival_ps"] = markers["engine_entry_ps"]
            request.setdefault("admitted_ps", now)
        if kind == "batch_issue" and key:
            for rid in event.get("batch_request_ids", []):
                if rid in requests:
                    requests[rid].setdefault("first_dispatch_ps", now)
            if "runner_bound_ps" in markers:
                runner = fields.setdefault("runner_envelope", dict(
                    profile_id=entry["dense_execution"]["runner_envelope"]["profile_id"],
                    hits=0, extended=0, service_ps=0, extrapolated=0, phases={}))
                runner["hits"] += 1
                runner["extended"] += int(markers["runner_extra_ps"] > 0)
                runner["service_ps"] += markers["runner_extra_ps"]
                runner["extrapolated"] += int("runner_extrapolated=1" in detail.split(";"))
                phase_stats = runner["phases"].setdefault(event.get("model_phase"), dict(
                    calls=0, extension_ps=0, device_path_ps=0, dispatch_ps=0, tail_ps=0))
                phase_stats["calls"] += 1
                for label, mark in [("extension_ps", "runner_extra_ps"),
                                    ("device_path_ps", "runner_device_path_ps"),
                                    ("dispatch_ps", "dispatch_service_ps"), ("tail_ps", "runner_tail_ps")]:
                    phase_stats[label] += markers[mark]
            calls[key] = dict(phase=event.get("model_phase"), issue_ps=now,
                              dispatch_service_ps=markers.get("dispatch_service_ps"),
                              dispatch_queue_ps=markers.get("dispatch_queue_ps"),
                              return_service_ps=None)
        if kind == "decode_step" and key in calls:
            # A whole batch shares one return cost, even with several outputs.
            call = calls[key]
            call["return_service_ps"] = markers.get("phase_service_ps")
            if request is not None and "first_token_ps" not in request:
                request["first_token_ps"] = now
                if "engine_ready_ps" in markers:
                    request["first_delivery"] = {
                        k: markers[k] for k in ("engine_ready_ps", "delivery_service_ps",
                                                "first_token_extra_ps", "delivery_order_wait_ps",
                                                "response_wait_ps", "response_service_ps",
                                                "write_wait_ps", "write_service_ps")
                        if k in markers}
                    if "write_service_ps" in markers and sum(request["first_delivery"].values()) != now:
                        raise ValueError("inconsistent first delivery timeline")
    for phase in ("prefill", "decode"):
        cohort = [c for c in calls.values() if c["phase"] == phase]
        for suffix, field in (("service", "return_service_ps"), ("dispatch", "dispatch_service_ps")):
            name = f"runtime_{phase}_{suffix}_ps"
            if name not in config:
                continue
            hits = [c[field] for c in cohort if c[field] is not None]
            status = "charged_per_call" if config[name] else "configured_zero"
            if not hits:
                status = "no_commit_evidence"
            elif len(hits) != len(cohort):
                status = "partial_call_evidence"
            fields[name] = dict(configured_ps=config[name], status=status, hits=len(hits),
                                calls=len(cohort), service_ps=sum(hits))
    for row in requests.values():
        if "admitted_ps" in row and "first_dispatch_ps" in row:
            row["admission_wait_ps"] = row["admitted_ps"] - row.get("engine_arrival_ps", row["arrival_ps"])
            row["ready_to_dispatch_ps"] = row["first_dispatch_ps"] - row["admitted_ps"]
    envelope = entry.get("dense_execution", {}).get("runner_envelope")
    if envelope:
        record = fields.setdefault("runner_envelope", dict(profile_id=envelope["profile_id"],
                                   hits=0, extended=0, service_ps=0, extrapolated=0, phases={}))
        expected = sum(c["phase"] in envelope["phases"] for c in calls.values())
        if record["hits"] != expected:
            raise ValueError("incomplete runner cost evidence")
        record["status"] = ("no_matching_call" if not expected else
                            "critical_extension" if record["extended"] else "covered_by_existing_path")
        for phase in envelope["phases"]:
            old = fields.get("runtime_" + phase + "_service_ps")
            if old and old.get("hits"):
                old["status"] = "joint_residual_includes_dispatch_and_return"
    return dict(schema_version="tilesim.runtime_cost_audit.v1",
                service_scope="dispatch and return per model call; client delivery per request; not additive E2E",
                parameters=fields, first_dispatch=requests,
                dispatch_queue_ps=sum(c["dispatch_queue_ps"] or 0 for c in calls.values()))
