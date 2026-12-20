#include "WindTunnelInternal.h"
#include "Core/TextSupport.h"

#include <algorithm>
#include <set>
#include <sstream>

namespace TileSim::Core {

namespace wind_tunnel {

namespace {

std::string resolve_fabric_fidelity(const Fabric::SimulationReport &report) {
    std::set<std::string> observed;
    for (const auto &record : report.timeline) {
        if (!record.fidelity_level.empty()) {
            observed.insert(record.fidelity_level);
        }
    }
    for (const auto &[_, stats] : report.module_stats) {
        if (!stats.fidelity_level.empty()) {
            observed.insert(stats.fidelity_level);
        }
    }

    if (observed.empty()) {
        return "not_available";
    }
    if (observed.size() == 1) {
        return *observed.begin();
    }
    return "mixed";
}

std::string claim_scope_impact_for_resolution(const std::string &resolution) {
    if (resolution == "downgraded") {
        return "This subsystem ran below the requested fidelity; TTFT, TPOT, and attribution "
               "claims must stay bounded.";
    }
    if (resolution == "fallback") {
        return "This subsystem triggered fallback behavior; do not treat it as calibrated or "
               "held-out evidence.";
    }
    if (resolution == "not_covered") {
        return "This subsystem is outside the current public evidence lane; claim scope must not "
               "rely on it.";
    }
    if (resolution == "expected_absence") {
        return "This subsystem is intentionally absent for the requested boundary and does not by "
               "itself invalidate the run.";
    }
    return "This subsystem does not currently narrow the declared claim scope.";
}

void add_fidelity_entry(ResolvedFidelityProfile &profile, const std::string &subsystem,
                        const std::string &requested_fidelity, const std::string &actual_fidelity,
                        const std::string &resolution, const std::string &detail) {
    ResolvedFidelityEntry entry;
    entry.subsystem = subsystem;
    entry.requested_fidelity = requested_fidelity;
    entry.actual_fidelity = actual_fidelity;
    entry.resolution = resolution;
    entry.state = resolution;
    entry.downgraded = resolution == "downgraded";
    entry.fallback = resolution == "fallback";
    entry.not_covered = resolution == "not_covered";
    entry.expected_absence = resolution == "expected_absence";
    entry.claim_scope_impact = claim_scope_impact_for_resolution(resolution);
    entry.detail = detail;
    profile.has_downgrades = profile.has_downgrades || entry.downgraded;
    profile.has_fallbacks = profile.has_fallbacks || entry.fallback;
    profile.has_not_covered = profile.has_not_covered || entry.not_covered;
    profile.has_expected_absence = profile.has_expected_absence || entry.expected_absence;
    profile.entries.push_back(entry);
}

void finalize_fidelity_profile(ResolvedFidelityProfile &profile) {
    if (profile.has_fallbacks) {
        profile.claim_scope_summary = "Fallback behavior was observed. Treat this run as bounded "
                                      "exploratory evidence unless S8 says otherwise.";
        return;
    }
    if (profile.has_downgrades) {
        profile.claim_scope_summary = "At least one subsystem ran below the requested fidelity. "
                                      "Keep TTFT, TPOT, and attribution claims bounded.";
        return;
    }
    if (profile.has_not_covered) {
        profile.claim_scope_summary = "Some subsystems are not yet covered on the public path. Do "
                                      "not present this run as end-to-end held-out validation.";
        return;
    }
    if (profile.has_expected_absence) {
        profile.claim_scope_summary =
            "The requested boundary intentionally skipped some subsystems. Interpret the result "
            "only within that bounded range.";
        return;
    }
    profile.claim_scope_summary = "The requested public path was covered without fidelity "
                                  "disagreement on the modeled subsystems.";
}

} // namespace

std::string normalize_requested_granularity_tier(const std::string &requested) {
    const std::string lowered = to_lower_copy(requested);
    if (lowered == "des") {
        return "des";
    }
    if (lowered == "cycle") {
        return "cycle";
    }
    return "analytical";
}

namespace {

bool fabric_report_contains_fidelity(const Fabric::SimulationReport &report,
                                     const std::string &fidelity) {
    for (const auto &record : report.timeline) {
        if (record.fidelity_level == fidelity) {
            return true;
        }
    }
    for (const auto &[_, stats] : report.module_stats) {
        if (stats.fidelity_level == fidelity) {
            return true;
        }
    }
    return false;
}

bool fabric_has_live_rtl_feedback(const S7HostResult& host) {
    return std::any_of(host.resource_semantic_report.fabric_timeline.begin(),
        host.resource_semantic_report.fabric_timeline.end(),[](const auto& record){
            const auto& attributes=record.resource_annotations;
            const auto solver=attributes.find("network_state_solver"),timeline=attributes.find("master_timeline");
            return solver!=attributes.end() && solver->second=="Cycle_RTL" &&
                   timeline!=attributes.end() && timeline->second=="DES";
        });
}

void add_capability_registry_entry(MultiGranularityProfile &profile, const std::string &subsystem,
                                   const std::string &subsystem_name,
                                   const std::string &analytical_capability,
                                   const std::string &des_capability,
                                   const std::string &cycle_capability,
                                   const std::string &des_contract_role,
                                   const bool des_required_for_host_contract) {
    MultiGranularityCapabilityEntry entry;
    entry.subsystem = subsystem;
    entry.subsystem_name = subsystem_name;
    entry.analytical_capability = analytical_capability;
    entry.des_capability = des_capability;
    entry.cycle_capability = cycle_capability;
    entry.des_contract_role = des_contract_role;
    entry.des_required_for_host_contract = des_required_for_host_contract;
    profile.capability_registry.push_back(entry);
}

void add_multi_granularity_entry(MultiGranularityProfile &profile, const std::string &subsystem,
                                 const std::string &subsystem_name,
                                 const std::string &analytical_status,
                                 const std::string &des_status, const std::string &cycle_status,
                                 const std::string &effective_tier, const std::string &evidence,
                                 const std::string &gap) {
    MultiGranularityEntry entry;
    entry.subsystem = subsystem;
    entry.subsystem_name = subsystem_name;
    entry.analytical_status = analytical_status;
    entry.des_status = des_status;
    entry.cycle_status = cycle_status;
    entry.effective_tier = effective_tier;
    entry.evidence = evidence;
    entry.gap = gap;
    if (des_status == "partial" || des_status == "bridge_only" || des_status == "not_implemented") {
        profile.has_des_gap = true;
    }
    if (cycle_status == "placeholder_only" || cycle_status == "planned" ||
        cycle_status == "not_implemented") {
        profile.has_cycle_gap = true;
    }
    profile.entries.push_back(entry);
}

} // namespace

MultiGranularityProfile build_multi_granularity_profile(const WindTunnelRunRequest &request,
                                                        const S7HostResult &host_result) {
    MultiGranularityProfile profile;
    SimulationRange profile_range;
    profile_range.mode = request.mode;
    profile_range.from_subsystem = request.from_subsystem;
    profile_range.to_subsystem = request.to_subsystem;
    profile_range.entry_trace = request.trace_path;
    profile_range.topology_profile = request.topology_path;
    profile_range.fidelity_policy = request.fidelity_policy;
    profile_range.fallback_policy = request.fallback_policy;
    const auto requested_tier = fidelity_tier_from_string(request.fidelity_policy);
    const auto range_resolution = resolve_range_fidelity(profile_range, requested_tier);
    profile.requested_tier = to_string(requested_tier);

    const bool has_runtime_events = host_result.execution_result.has_runtime_event_trace;
    const bool has_runtime_des_ordering =
        has_runtime_events &&
        host_result.execution_result.runtime_event_summary.has_des_ordering_evidence;
    const bool has_runtime_memory_pressure_feedback =
        has_runtime_events &&
        host_result.execution_result.runtime_event_summary.has_memory_pressure_feedback_evidence;
    const bool has_runtime_fabric_backpressure_feedback =
        has_runtime_events && host_result.execution_result.runtime_event_summary
                                  .has_fabric_backpressure_feedback_evidence;
    const bool has_resource_convergence =
        host_result.execution_result.has_resource_convergence_report &&
        host_result.execution_result.resource_convergence_report.complete();
    const bool has_memory_des_events =
        host_result.execution_result.has_memory_event_summary &&
        host_result.execution_result.memory_event_summary.has_des_event_evidence;
    const bool has_memory_pressure_evidence =
        host_result.execution_result.has_memory_event_summary &&
        host_result.execution_result.memory_event_summary.has_pressure_timing_evidence;
    const bool has_memory_page_contention_evidence =
        host_result.execution_result.has_memory_event_summary &&
        host_result.execution_result.memory_event_summary.has_page_contention_evidence;
    const bool has_memory_eviction_evidence =
        host_result.execution_result.has_memory_event_summary &&
        host_result.execution_result.memory_event_summary.has_eviction_timing_evidence;
    const bool has_device_des_tasks =
        host_result.execution_result.has_device_task_summary &&
        host_result.execution_result.device_task_summary.has_des_task_evidence;
    const bool has_device_stream_occupancy_evidence =
        host_result.execution_result.has_device_task_summary &&
        host_result.execution_result.device_task_summary.has_stream_occupancy_evidence;
    const bool has_device_contention_delay_evidence =
        host_result.execution_result.has_device_task_summary &&
        host_result.execution_result.device_task_summary.has_contention_delay_evidence;
    const bool has_collective_des_phases =
        host_result.execution_result.has_collective_phase_summary &&
        host_result.execution_result.collective_phase_summary.has_des_phase_evidence;
    const bool has_fabric_timeline = !host_result.execution_result.fabric_report.timeline.empty();
    const bool has_live_rtl = fabric_has_live_rtl_feedback(host_result);
    const bool has_fabric_des = has_live_rtl ||
        fabric_report_contains_fidelity(host_result.execution_result.fabric_report, "des");
    const bool host_des_contract_verified = has_runtime_des_ordering && has_memory_des_events &&
                                            has_device_des_tasks && has_collective_des_phases &&
                                            has_fabric_des;

    for (const auto &capability : canonical_subsystem_fidelity_capabilities()) {
        add_capability_registry_entry(profile, to_string(capability.subsystem),
                                      capability.subsystem_name, capability.analytical_capability,
                                      capability.des_capability,
                                      has_live_rtl && capability.subsystem==SubsystemId::S6 ?
                                          "implemented_local_credit_link" : capability.cycle_capability,
                                      capability.des_contract_role,
                                      capability.des_required_for_host_contract);
    }

    if (profile.requested_tier == "des") {
        profile.des_required_subsystem_count = 6;
        profile.des_satisfied_subsystem_count =
            (has_runtime_des_ordering ? 1 : 0) + (has_memory_des_events ? 1 : 0) +
            (has_device_des_tasks ? 1 : 0) + (has_collective_des_phases ? 1 : 0) +
            (has_fabric_des ? 1 : 0) + (host_des_contract_verified ? 1 : 0);
        if (!has_runtime_des_ordering) {
            profile.des_contract_gaps.push_back("runtime_policy_des_evidence_missing");
        }
        if (!has_memory_des_events) {
            profile.des_contract_gaps.push_back("memory_kv_des_evidence_missing");
        }
        if (!has_device_des_tasks) {
            profile.des_contract_gaps.push_back("device_task_des_evidence_missing");
        }
        if (!has_collective_des_phases) {
            profile.des_contract_gaps.push_back("collective_phase_des_evidence_missing");
        }
        if (!has_fabric_des) {
            profile.des_contract_gaps.push_back("fabric_des_evidence_missing");
        }
        if (!host_des_contract_verified) {
            profile.des_contract_gaps.push_back("host_des_contract_not_satisfied");
        }
        profile.des_contract_state = profile.des_contract_gaps.empty() ? "enforced" : "partial";
    }

    add_multi_granularity_entry(profile, "S0", "工作负载与追踪", "implemented", "not_required",
                                "not_applicable", "analytical",
                                "Workload replay, synthetic generation, provenance, and "
                                "workload-to-runtime lowering are available.",
                                "No independent DES tier is required for this subsystem yet.");
    add_multi_granularity_entry(
        profile, "S1", "运行时与策略", "implemented",
        has_runtime_des_ordering ? "implemented"
                                 : (has_runtime_events ? "partial" : "not_implemented"),
        "not_applicable",
        has_runtime_des_ordering ? "des" : (has_runtime_events ? "des_partial" : "analytical"),
        has_runtime_des_ordering
            ? (has_runtime_memory_pressure_feedback && has_runtime_fabric_backpressure_feedback
                   ? "Runtime event trace passed DES ordering checks and observed memory-pressure "
                     "plus fabric_backpressure feedback from fabric queue/congestion delay."
                   : (has_runtime_fabric_backpressure_feedback
                          ? "Runtime event trace passed DES ordering checks and observed "
                            "fabric_backpressure feedback from fabric queue/congestion delay."
                          : (has_runtime_memory_pressure_feedback
                                 ? "Runtime event trace passed DES ordering checks and observed "
                                   "memory-pressure backpressure through memory_backpressure "
                                   "events."
                                 : "Runtime event trace passed DES ordering checks: monotonic "
                                   "event time, contiguous logical steps, explicit scheduling "
                                   "decisions, and backpressure-event support when pressure "
                                   "signals fire.")))
            : (has_runtime_events
                   ? "Runtime event traces expose arrival, admission, batching, decode, "
                     "completion, and PD handoff readiness on a shared timeline."
                   : "Runtime event traces were not emitted for this boundary."),
        has_runtime_des_ordering
            ? (has_runtime_fabric_backpressure_feedback
                   ? "Fabric-origin backpressure is represented as a runtime feedback event, and "
                     "the fabric_backpressure_aware scheduler can prefer decode work while "
                     "throttling prefill batches; calibrated closed-loop response remains planned."
                   : (has_runtime_memory_pressure_feedback
                          ? "Runtime memory-pressure feedback is represented on the shared event "
                            "timeline; fabric-origin backpressure feedback was not triggered by "
                            "this run."
                          : "Backpressure feedback events are supported but were not triggered by "
                            "this run."))
            : (has_runtime_events ? "Runtime events exist, but ordering evidence is incomplete."
                                  : "Runtime DES evidence is missing for this boundary."));
    add_multi_granularity_entry(profile, "S2", "执行抽象", "implemented", "not_required",
                                "not_applicable", "analytical",
                                "Execution abstraction is a semantic lowering boundary, not an "
                                "independent simulator tier today.",
                                "No DES gap is counted for this semantic boundary.");
    add_multi_granularity_entry(
        profile, "S3", "内存与KV缓存", "implemented",
        has_memory_des_events ? "implemented"
                              : (has_resource_convergence ? "bridge_only" : "not_implemented"),
        "not_implemented",
        has_memory_des_events
            ? "des"
            : (has_resource_convergence ? "analytical_to_des_bridge" : "analytical"),
        has_memory_des_events
            ? (host_result.execution_result.has_dense_resource_evidence
                   ? "Memory/KV operations have dependency-ordered completion evidence on the DES timeline; pressure, handoff and eviction coverage must be inspected separately."
                   : "Memory/KV trace passed DES dependency-order checks across allocation, handoff, growth, pressure, and page-contention events.")
            : (has_resource_convergence ? "Memory and KV semantics are matched through resource "
                                          "convergence into fabric events."
                                        : "Memory and KV semantics did not converge into fabric "
                                          "events for this boundary."),
        has_memory_des_events
            ? (has_memory_pressure_evidence && has_memory_page_contention_evidence
                   ? (has_memory_eviction_evidence
                          ? "Memory/KV includes event-level pressure, eviction, and "
                            "page-contention evidence; held-out eviction validation remains future "
                            "work."
                          : "Memory/KV includes event-level pressure and page-contention evidence; "
                            "eviction events are supported when traces contain victims, and "
                            "held-out eviction validation remains future work.")
                   : "Memory/KV has event-level ordering evidence; pressure, eviction, and "
                     "page-contention timing are not fully populated for this run.")
            : (has_resource_convergence
                   ? "Memory/KV contributes to DES evidence through fabric convergence, but it is "
                     "not yet an independent event-level memory subsystem."
                   : "Memory/KV DES evidence is missing for this boundary."));
    add_multi_granularity_entry(
        profile, "S4", "设备性能", "implemented",
        has_device_des_tasks ? "implemented" : "not_implemented", "planned",
        has_device_des_tasks ? "des" : "analytical",
        has_device_des_tasks
            ? (has_device_stream_occupancy_evidence && has_device_contention_delay_evidence
                   ? "Device task trace passed DES dependency-order checks across prefill/decode "
                     "tasks with stream occupancy and contention-delay evidence."
                   : "Device task trace passed DES dependency-order checks across prefill/decode "
                     "task execution estimates.")
            : "Device timing is currently shape/profile-aware analytical evidence matched into "
              "fabric phases.",
        has_device_des_tasks
            ? (has_device_stream_occupancy_evidence && has_device_contention_delay_evidence
                   ? "Device task ordering, stream occupancy, and contention-delay estimates are "
                     "explicit DES evidence; held-out validation and cycle-informed hotspot "
                     "refinement remain planned."
                   : "Device task ordering is explicit DES evidence; stream/contention estimates "
                     "and cycle-informed hotspot refinement remain planned.")
            : "Device performance has no independent DES tier yet; cycle-informed hotspot "
              "refinement is planned.");
    add_multi_granularity_entry(
        profile, "S5", "集合通信语义", "implemented",
        has_collective_des_phases ? "implemented"
                                  : (has_resource_convergence ? "bridge_only" : "not_implemented"),
        "not_applicable",
        has_collective_des_phases
            ? "des"
            : (has_resource_convergence ? "analytical_to_des_bridge" : "analytical"),
        has_collective_des_phases
            ? "Collective phase trace passed DES dependency-order checks across collective phase "
              "demand."
            : (has_resource_convergence
                   ? "Collective demand and dependencies are preserved into fabric realization."
                   : "Collective semantics did not converge into fabric events for this boundary."),
        has_collective_des_phases
            ? "Collective phase ordering is explicit DES evidence; fabric scheduling remains owned "
              "by the network/topology subsystem."
            : (has_resource_convergence
                   ? "Collective semantics feed DES fabric execution but are not a separate event "
                     "scheduler."
                   : "Collective-to-fabric DES bridge is missing for this boundary."));
    add_multi_granularity_entry(
        profile, "S6", "网络拓扑与互连", "implemented",
        has_fabric_des ? "implemented" : "not_implemented",
        has_live_rtl ? "implemented_local_credit_link" : "not_observed",
        has_live_rtl ? "des_with_local_cycle" :
            (has_fabric_des ? "des" : (has_fabric_timeline ? "analytical" : "not_available")),
        has_live_rtl ? "Persistent Verilator credit-link state was stepped by the current DES timeline; native completion and pressure fed execution dependencies."
            : (has_fabric_des ? "Fabric modules emitted DES timeline evidence with queue and congestion timing."
                              : "No DES fabric module evidence was observed in this run."),
        has_live_rtl ? "Cycle evidence covers only the fixed credit-link unit; device service remains analytical/Profile-driven and arbitrary live backend state migration is not implied."
            : "No local RTL execution was observed in this run; full-model Cycle is not supported.");
    add_multi_granularity_entry(
        profile, "S7", "统一仿真内核", host_des_contract_verified ? "implemented" : "partial",
        host_des_contract_verified
            ? "implemented"
            : (has_runtime_events || has_fabric_timeline ? "partial" : "not_implemented"),
        "not_implemented", host_des_contract_verified ? "des" : "des_partial",
        host_des_contract_verified
            ? "Host DES fidelity contract verified across modeled subsystems on one execution "
              "envelope."
            : "The hosted path aggregates runtime events, resource convergence, fabric timeline, "
              "validation, and metrics outputs.",
        host_des_contract_verified
            ? "Held-out validation remains separate from the host DES execution contract."
            : "The host orchestrates evidence on one time axis, but requested fidelity is not yet "
              "a hard execution contract.");
    add_multi_granularity_entry(
        profile, "S8", "校准与验证", "reports_only",
        host_des_contract_verified ? "implemented" : "reports_only", "reports_only",
        host_des_contract_verified ? "contract_reporting" : "reporting",
        host_des_contract_verified ? "Validation artifacts carry the DES contract summary while "
                                     "preserving synthetic versus held-out claim boundaries."
                                   : "Validation reports distinguish synthetic consistency from "
                                     "held-out real-trace lanes.",
        host_des_contract_verified
            ? "Held-out per-tier validation gates remain separate from DES contract reporting."
            : "Per-tier validation gates are not complete.");
    add_multi_granularity_entry(
        profile, "S9", "指标与归因", "implemented",
        host_des_contract_verified ? "implemented" : "consumes_evidence", "not_implemented",
        host_des_contract_verified ? "contract_reporting" : "reporting",
        host_des_contract_verified
            ? "Metrics artifacts carry the DES contract summary and fidelity_control block "
              "alongside request, tail, resource, and fabric attribution."
            : "Metrics and tail attribution consume runtime, resource convergence, and fabric "
              "evidence when available.",
        host_des_contract_verified
            ? "Calibration-aware tail explanations and per-subsystem downgrade ranking remain "
              "future work."
            : "Metrics report does not yet expose a dedicated per-tier completeness section.");

    if (profile.requested_tier == "des") {
        profile.requested_tier_state =
            range_resolution.has_fail_closed_entries ? "unsupported" : "supported";
        profile.unsupported_reason = range_resolution.dominant_reason;
        profile.des_completion_state = profile.has_des_gap ? "partial" : "complete";
        if (profile.des_contract_state.empty() || profile.des_contract_state == "not_requested") {
            profile.des_contract_state = profile.has_des_gap ? "partial" : "enforced";
        }
    } else if (profile.requested_tier == "cycle") {
        profile.requested_tier_state =
            range_resolution.has_fail_closed_entries ? "unsupported" : "supported";
        profile.unsupported_reason = range_resolution.dominant_reason.empty()
                                         ? "cycle_tier_not_implemented"
                                         : range_resolution.dominant_reason;
        profile.des_completion_state = "not_requested";
        profile.des_contract_state = "not_requested";
    } else {
        profile.requested_tier_state =
            range_resolution.has_fail_closed_entries ? "unsupported" : "supported";
        profile.unsupported_reason = range_resolution.dominant_reason;
        profile.des_completion_state = "not_requested";
    }

    if (profile.requested_tier_state == "unsupported") {
        profile.summary = "Cycle-level simulation is not implemented as a defensible fidelity "
                          "tier; the run remains bounded to analytical and DES evidence.";
    } else if (profile.des_completion_state == "complete") {
        profile.summary =
            "DES evidence is complete for every modeled subsystem that requires a DES tier in this "
            "boundary; held-out validation remains a separate claim.";
    } else if (profile.des_completion_state == "partial") {
        profile.summary = "DES evidence is present but not complete across the full modeled path; "
                          "host and validation gaps remain explicit.";
    } else {
        profile.summary =
            "Analytical execution is the default; DES capability is reported for visibility.";
    }
    return profile;
}

ResolvedFidelityProfile build_resolved_fidelity_profile(const WindTunnelRunRequest &request,
                                                        const S7HostResult &host_result) {
    ResolvedFidelityProfile profile;
    profile.range_label = host_result.execution_envelope.range_label.empty()
                              ? range_label(request.from_subsystem, request.to_subsystem)
                              : host_result.execution_envelope.range_label;

    const std::string requested =
        request.fidelity_policy.empty() ? "default" : request.fidelity_policy;
    const bool requested_des = to_lower_copy(requested) == "des";
    const bool has_runtime_des_ordering =
        host_result.execution_result.has_runtime_event_trace &&
        host_result.execution_result.runtime_event_summary.has_des_ordering_evidence;
    const bool has_memory_des_events =
        host_result.execution_result.has_memory_event_summary &&
        host_result.execution_result.memory_event_summary.has_des_event_evidence;
    const bool has_device_des_tasks =
        host_result.execution_result.has_device_task_summary &&
        host_result.execution_result.device_task_summary.has_des_task_evidence;
    const bool has_collective_des_phases =
        host_result.execution_result.has_collective_phase_summary &&
        host_result.execution_result.collective_phase_summary.has_des_phase_evidence;
    const std::string runtime_actual =
        requested_des && has_runtime_des_ordering ? "des" : "analytical";
    const std::string memory_actual = requested_des && has_memory_des_events ? "des" : "analytical";
    const std::string device_actual = requested_des && has_device_des_tasks ? "des" : "analytical";
    const std::string collective_actual =
        requested_des && has_collective_des_phases ? "des" : "analytical";
    const bool has_live_rtl = fabric_has_live_rtl_feedback(host_result);
    const bool has_fabric_des = has_live_rtl ||
        fabric_report_contains_fidelity(host_result.execution_result.fabric_report, "des");
    const std::string s6_observed_fidelity =
        resolve_fabric_fidelity(host_result.execution_result.fabric_report);
    const std::string s6_actual = requested_des && has_fabric_des ? "des" : s6_observed_fidelity;
    const bool s6_requested_des_satisfied = requested_des && has_fabric_des;
    const bool s6_has_fabric_fallback_reasons =
        !host_result.execution_result.fabric_report.fallback_reasons.empty();
    const bool s6_has_fidelity_fallback =
        s6_has_fabric_fallback_reasons && !s6_requested_des_satisfied;
    const bool resource_semantics_complete =
        request.to_subsystem == SubsystemId::S6 &&
        (host_result.execution_result.has_dense_resource_evidence ||
         (host_result.execution_result.has_resource_convergence_report &&
          host_result.execution_result.resource_convergence_report.complete()));
    const auto add_resource_semantics_entries = [&]() {
        if (resource_semantics_complete) {
            add_fidelity_entry(
                profile, "S3", requested, memory_actual, "covered",
                has_memory_des_events
                    ? "Memory and KV semantics include dependency-ordered DES event evidence "
                      "before resource convergence."
                    : "Memory and KV semantics are generated from execution abstraction and "
                      "matched through resource convergence before fabric realization.");
            add_fidelity_entry(
                profile, "S4", requested, device_actual, "covered",
                has_device_des_tasks
                    ? "Device-performance semantics include dependency-ordered DES task evidence "
                      "before resource convergence."
                    : "Device-performance semantics are generated from execution abstraction and "
                      "matched through resource convergence before fabric realization.");
            return;
        }
        add_fidelity_entry(
            profile, "S3", requested, "not_covered", "not_covered",
            "This public path did not emit a complete S3 resource-convergence lane.");
        add_fidelity_entry(
            profile, "S4", requested, "not_covered", "not_covered",
            "This public path did not emit a complete S4 resource-convergence lane.");
    };

    switch (request.from_subsystem) {
    case SubsystemId::S0:
        add_fidelity_entry(
            profile, "S0", requested, "analytical", "covered",
            "Canonical S0 workload trace is loaded and lowered through the hosted path.");
        add_fidelity_entry(
            profile, "S1", requested, runtime_actual, "covered",
            has_runtime_des_ordering
                ? "Runtime policy flow emits dependency-ordered DES runtime events in the hosted "
                  "path."
                : "Runtime policy flow is simulated through the hosted runtime path.");
        if (request.to_subsystem == SubsystemId::S1) {
            add_fidelity_entry(profile, "S2", requested, "expected_absence", "expected_absence",
                               "The requested boundary stops at S1, so S2 execution abstraction is "
                               "intentionally absent.");
            add_fidelity_entry(profile, "S3", requested, "expected_absence", "expected_absence",
                               "The requested boundary stops at S1, so S3 memory modeling is "
                               "intentionally absent.");
            add_fidelity_entry(profile, "S4", requested, "expected_absence", "expected_absence",
                               "The requested boundary stops at S1, so S4 device modeling is "
                               "intentionally absent.");
            add_fidelity_entry(profile, "S5", requested, "expected_absence", "expected_absence",
                               "The requested boundary stops at S1, so S5 collective semantics are "
                               "intentionally absent.");
        } else {
            add_fidelity_entry(profile, "S2", requested, "analytical", "covered",
                               "Execution abstraction is lowered from runtime outputs before "
                               "collective realization.");
            add_resource_semantics_entries();
            add_fidelity_entry(profile, "S5", requested, collective_actual, "covered",
                               has_collective_des_phases
                                   ? "Collective semantics include dependency-ordered DES phase "
                                     "evidence after lowering."
                                   : "Collective semantics are reached through lowering rather "
                                     "than a standalone S5 trace.");
        }
        break;
    case SubsystemId::S1:
        add_fidelity_entry(
            profile, "S0", requested, "expected_absence", "expected_absence",
            "The run starts from an S1 canonical boundary, so S0 is intentionally absent.");
        add_fidelity_entry(
            profile, "S1", requested, runtime_actual, "covered",
            has_runtime_des_ordering
                ? "Runtime policy flow emits dependency-ordered DES runtime events in the hosted "
                  "path."
                : "Runtime policy flow is simulated through the hosted runtime path.");
        add_fidelity_entry(
            profile, "S2", requested, "analytical", "covered",
            "Execution abstraction is lowered from runtime outputs before collective realization.");
        if (request.to_subsystem == SubsystemId::S2) {
            add_fidelity_entry(profile, "S3", requested, "expected_absence", "expected_absence",
                               "The requested boundary stops at S2, so S3 memory modeling is "
                               "intentionally absent.");
            add_fidelity_entry(profile, "S4", requested, "expected_absence", "expected_absence",
                               "The requested boundary stops at S2, so S4 device modeling is "
                               "intentionally absent.");
            add_fidelity_entry(profile, "S5", requested, "expected_absence", "expected_absence",
                               "The requested boundary stops at S2, so S5 collective semantics are "
                               "intentionally absent.");
        } else {
            add_resource_semantics_entries();
            add_fidelity_entry(profile, "S5", requested, collective_actual, "covered",
                               has_collective_des_phases
                                   ? "Collective semantics include dependency-ordered DES phase "
                                     "evidence after lowering."
                                   : "Collective semantics are reached through lowering rather "
                                     "than a standalone S5 trace.");
        }
        break;
    case SubsystemId::S2:
        add_fidelity_entry(
            profile, "S0", requested, "expected_absence", "expected_absence",
            "The run starts from an S2 canonical boundary, so S0 is intentionally absent.");
        add_fidelity_entry(
            profile, "S1", requested, "expected_absence", "expected_absence",
            "The run starts from an S2 canonical boundary, so S1 is intentionally absent.");
        add_fidelity_entry(profile, "S2", requested, "analytical", "covered",
                           "S2 trace enters the hosted path directly.");
        if (request.to_subsystem == SubsystemId::S5) {
            add_fidelity_entry(profile, "S3", requested, "expected_absence", "expected_absence",
                               "The requested boundary stops at S5, so S3 memory modeling is "
                               "intentionally absent.");
            add_fidelity_entry(profile, "S4", requested, "expected_absence", "expected_absence",
                               "The requested boundary stops at S5, so S4 device modeling is "
                               "intentionally absent.");
        } else {
            add_resource_semantics_entries();
        }
        add_fidelity_entry(
            profile, "S5", requested, collective_actual, "covered",
            has_collective_des_phases
                ? "Collective semantics include dependency-ordered DES phase evidence after "
                  "lowering."
                : "Collective semantics are lowered from S2 before fabric realization.");
        break;
    case SubsystemId::S5:
        add_fidelity_entry(
            profile, "S0", requested, "expected_absence", "expected_absence",
            "The run starts from an S5 canonical boundary, so S0 is intentionally absent.");
        add_fidelity_entry(
            profile, "S1", requested, "expected_absence", "expected_absence",
            "The run starts from an S5 canonical boundary, so S1 is intentionally absent.");
        add_fidelity_entry(
            profile, "S2", requested, "expected_absence", "expected_absence",
            "The run starts from an S5 canonical boundary, so S2 is intentionally absent.");
        add_fidelity_entry(profile, "S3", requested, "expected_absence", "expected_absence",
                           "The run starts from an S5 canonical boundary, so standalone S3 "
                           "modeling is intentionally absent.");
        add_fidelity_entry(profile, "S4", requested, "expected_absence", "expected_absence",
                           "The run starts from an S5 canonical boundary, so standalone S4 "
                           "modeling is intentionally absent.");
        add_fidelity_entry(profile, "S5", requested, collective_actual, "covered",
                           has_collective_des_phases
                               ? "S5 collective trace enters the hosted path with "
                                 "dependency-ordered DES phase evidence."
                               : "S5 collective trace enters the hosted path directly.");
        break;
    case SubsystemId::S3:
        add_fidelity_entry(
            profile, "S0", requested, "expected_absence", "expected_absence",
            "The run starts from an S3 canonical boundary, so S0 is intentionally absent.");
        add_fidelity_entry(
            profile, "S1", requested, "expected_absence", "expected_absence",
            "The run starts from an S3 canonical boundary, so S1 is intentionally absent.");
        add_fidelity_entry(
            profile, "S2", requested, "expected_absence", "expected_absence",
            "The run starts from an S3 canonical boundary, so S2 is intentionally absent.");
        add_fidelity_entry(
            profile, "S3", requested, memory_actual, "covered",
            has_memory_des_events
                ? "S3 memory trace enters the hosted path with dependency-ordered DES event "
                  "evidence."
                : "S3 memory trace enters the hosted path directly as bounded resource evidence.");
        add_fidelity_entry(profile, "S4", requested, "expected_absence", "expected_absence",
                           "The run starts from an S3 canonical boundary, so standalone S4 "
                           "modeling is intentionally absent.");
        add_fidelity_entry(
            profile, "S5", requested, "expected_absence", "expected_absence",
            "The run starts from an S3 canonical boundary without collective semantics.");
        break;
    case SubsystemId::S4:
        add_fidelity_entry(
            profile, "S0", requested, "expected_absence", "expected_absence",
            "The run starts from an S4 canonical boundary, so S0 is intentionally absent.");
        add_fidelity_entry(
            profile, "S1", requested, "expected_absence", "expected_absence",
            "The run starts from an S4 canonical boundary, so S1 is intentionally absent.");
        add_fidelity_entry(
            profile, "S2", requested, "expected_absence", "expected_absence",
            "The run starts from an S4 canonical boundary, so S2 is intentionally absent.");
        add_fidelity_entry(profile, "S3", requested, "expected_absence", "expected_absence",
                           "The run starts from an S4 canonical boundary, so standalone S3 "
                           "modeling is intentionally absent.");
        add_fidelity_entry(
            profile, "S4", requested, device_actual, "covered",
            has_device_des_tasks
                ? "S4 device trace enters the hosted path with dependency-ordered DES task "
                  "evidence."
                : "S4 device trace enters the hosted path directly as bounded resource evidence.");
        add_fidelity_entry(
            profile, "S5", requested, "expected_absence", "expected_absence",
            "The run starts from an S4 canonical boundary without collective semantics.");
        break;
    default:
        add_fidelity_entry(
            profile, to_string(request.from_subsystem), requested, "not_available", "not_covered",
            "This public wind-tunnel path is not implemented for the requested entry subsystem.");
        break;
    }

    std::string s6_resolution = "covered";
    std::string s6_detail;
    if (request.to_subsystem != SubsystemId::S6) {
        s6_resolution = "expected_absence";
        s6_detail =
            "The requested boundary ends before Fabric realization, so S6 is intentionally absent.";
    } else if (s6_actual == "not_available") {
        s6_resolution = "not_covered";
        s6_detail = "Fabric realization did not emit execution records.";
    } else if (s6_has_fidelity_fallback) {
        s6_resolution = "fallback";
        s6_detail =
            host_result.execution_result.fabric_report.timeline.empty()
                ? "Fabric realization did not emit execution records."
                : "Fabric realization emitted " +
                      std::to_string(host_result.execution_result.fabric_report.timeline.size()) +
                      " execution record(s).";
    } else if (s6_actual != requested && requested != "default") {
        s6_resolution = "downgraded";
        s6_detail = "Fabric realization emitted " +
                    std::to_string(host_result.execution_result.fabric_report.timeline.size()) +
                    " execution record(s).";
    } else {
        s6_detail =
            host_result.execution_result.fabric_report.timeline.empty()
                ? "Fabric realization did not emit execution records."
                : "Fabric realization emitted " +
                      std::to_string(host_result.execution_result.fabric_report.timeline.size()) +
                      " execution record(s).";
    }

    add_fidelity_entry(profile, "S6", requested,
                       s6_resolution == "expected_absence" ? "expected_absence" : s6_actual,
                       s6_resolution, s6_detail);
    finalize_fidelity_profile(profile);
    return profile;
}

std::string fidelity_resolution_record_to_json(const FidelityResolutionRecord &record) {
    std::ostringstream out;
    out << "{" << "\"subsystem\":\"" << escape_json_string(record.subsystem) << "\","
        << "\"requested_fidelity\":\"" << escape_json_string(record.requested_fidelity) << "\","
        << "\"actual_fidelity\":\"" << escape_json_string(record.actual_fidelity) << "\","
        << "\"resolution\":\"" << escape_json_string(record.resolution) << "\"," << "\"state\":\""
        << escape_json_string(record.state) << "\","
        << "\"downgraded\":" << (record.downgraded ? "true" : "false") << ","
        << "\"fallback\":" << (record.fallback ? "true" : "false") << ","
        << "\"not_covered\":" << (record.not_covered ? "true" : "false") << ","
        << "\"expected_absence\":" << (record.expected_absence ? "true" : "false") << ","
        << "\"claim_scope_impact\":\"" << escape_json_string(record.claim_scope_impact) << "\","
        << "\"detail\":\"" << escape_json_string(record.detail) << "\"" << "}";
    return out.str();
}

namespace {

FidelityResolutionRecord make_fidelity_resolution_record(const ResolvedFidelityEntry &entry) {
    FidelityResolutionRecord record;
    record.subsystem = entry.subsystem;
    record.requested_fidelity = entry.requested_fidelity;
    record.actual_fidelity = entry.actual_fidelity;
    record.resolution = entry.resolution;
    record.state = entry.state;
    record.downgraded = entry.downgraded;
    record.fallback = entry.fallback;
    record.not_covered = entry.not_covered;
    record.expected_absence = entry.expected_absence;
    record.claim_scope_impact = entry.claim_scope_impact;
    record.detail = entry.detail;
    return record;
}

} // namespace

void populate_metrics_resolution_control(MetricsReport &metrics_report,
                                         const ResolvedFidelityProfile &profile) {
    metrics_report.resolution_range_label = profile.range_label;
    metrics_report.resolution_has_downgrades = profile.has_downgrades;
    metrics_report.resolution_has_fallbacks = profile.has_fallbacks;
    metrics_report.resolution_has_not_covered = profile.has_not_covered;
    metrics_report.resolution_has_expected_absence = profile.has_expected_absence;
    metrics_report.resolution_claim_scope_summary = profile.claim_scope_summary;

    const ResolvedFidelityEntry *dominant = nullptr;
    const auto consider_dominant = [&](const ResolvedFidelityEntry &entry) {
        if (dominant == nullptr) {
            dominant = &entry;
        }
    };

    metrics_report.resolution_entries.clear();
    for (const auto &entry : profile.entries) {
        metrics_report.resolution_entries.push_back(make_fidelity_resolution_record(entry));
        if (entry.downgraded) {
            ++metrics_report.resolution_downgrade_count;
        }
        if (entry.fallback) {
            ++metrics_report.resolution_fallback_count;
            consider_dominant(entry);
        }
        if (entry.not_covered) {
            ++metrics_report.resolution_not_covered_count;
            if (dominant == nullptr || dominant->fallback == false) {
                consider_dominant(entry);
            }
        }
        if (entry.expected_absence) {
            ++metrics_report.resolution_expected_absence_count;
        }
    }

    if (dominant == nullptr) {
        for (const auto &entry : profile.entries) {
            if (entry.downgraded) {
                dominant = &entry;
                break;
            }
        }
    }
    if (dominant == nullptr) {
        for (const auto &entry : profile.entries) {
            if (entry.not_covered) {
                dominant = &entry;
                break;
            }
        }
    }
    if (dominant == nullptr) {
        for (const auto &entry : profile.entries) {
            if (entry.expected_absence) {
                dominant = &entry;
                break;
            }
        }
    }

    if (dominant != nullptr) {
        metrics_report.resolution_dominant_resolution = dominant->resolution;
        metrics_report.resolution_dominant_subsystem = dominant->subsystem;
        metrics_report.resolution_dominant_detail = dominant->detail;
    }
}

void append_fidelity_scope_evidence(TailCauseChainReport &report,
                                    const ResolvedFidelityProfile &profile) {
    report.attribution_ranking.erase(
        std::remove_if(report.attribution_ranking.begin(), report.attribution_ranking.end(),
                       [](const TailAttributionRankRecord &record) {
                           return record.component_code.find("fidelity_scope_") == 0;
                       }),
        report.attribution_ranking.end());

    for (const auto &entry : profile.entries) {
        if (!entry.not_covered && !entry.fallback && !entry.downgraded) {
            continue;
        }
        const std::string evidence_link =
            "ResolvedFidelityProfile:" + entry.subsystem + ":" + entry.resolution;
        if (std::find(report.validation_links.begin(), report.validation_links.end(),
                      evidence_link) == report.validation_links.end()) {
            report.validation_links.push_back(evidence_link);
        }
    }
}

void populate_validation_resolution_control(ValidationReport &validation_report,
                                            const ResolvedFidelityProfile &profile) {
    validation_report.resolution_range_label = profile.range_label;
    validation_report.resolution_has_downgrades = profile.has_downgrades;
    validation_report.resolution_has_fallbacks = profile.has_fallbacks;
    validation_report.resolution_has_not_covered = profile.has_not_covered;
    validation_report.resolution_has_expected_absence = profile.has_expected_absence;
    validation_report.resolution_claim_scope_summary = profile.claim_scope_summary;

    validation_report.resolution_entries.clear();
    const ResolvedFidelityEntry *dominant = nullptr;
    for (const auto &entry : profile.entries) {
        validation_report.resolution_entries.push_back(make_fidelity_resolution_record(entry));
        if (entry.downgraded) {
            ++validation_report.resolution_downgrade_count;
        }
        if (entry.fallback) {
            ++validation_report.resolution_fallback_count;
            if (dominant == nullptr) {
                dominant = &entry;
            }
        }
        if (entry.not_covered) {
            ++validation_report.resolution_not_covered_count;
            if (dominant == nullptr || !dominant->fallback) {
                dominant = &entry;
            }
        }
        if (entry.expected_absence) {
            ++validation_report.resolution_expected_absence_count;
        }
    }
    if (dominant == nullptr) {
        for (const auto &entry : profile.entries) {
            if (entry.downgraded) {
                dominant = &entry;
                break;
            }
        }
    }
    if (dominant == nullptr) {
        for (const auto &entry : profile.entries) {
            if (entry.expected_absence) {
                dominant = &entry;
                break;
            }
        }
    }
    if (dominant != nullptr) {
        validation_report.resolution_dominant_resolution = dominant->resolution;
        validation_report.resolution_dominant_subsystem = dominant->subsystem;
        validation_report.resolution_dominant_detail = dominant->detail;
    }
}

BottleneckReport build_bottleneck_report(const S7HostResult &host_result) {
    BottleneckReport report;
    if (host_result.has_tail_cause_chain_report &&
        !host_result.tail_cause_chain_report.contributing_factors.empty()) {
        const auto *selected = &host_result.tail_cause_chain_report.contributing_factors.front();
        for (const auto &factor : host_result.tail_cause_chain_report.contributing_factors) {
            if (factor.factor_code == "request_fabric_phase_hotspot") {
                selected = &factor;
                break;
            }
            if (factor.factor_code == "request_fabric_delay_split") {
                selected = &factor;
                continue;
            }
            if (selected->factor_code != "request_fabric_delay_split" &&
                selected->factor_code != "request_fabric_phase_hotspot" &&
                factor.score > selected->score) {
                selected = &factor;
            }
        }
        report.primary_subsystem = to_string(selected->subsystem);
        report.title = "Tail-latency dominant factor";
        report.detail = selected->detail;
        report.supporting_artifacts = {"tail_cause_chain_report", "validation_report"};
        return report;
    }

    if (!host_result.execution_result.fabric_report.hotspots.empty()) {
        const auto &hotspot = host_result.execution_result.fabric_report.hotspots.front();
        report.primary_subsystem = "S6";
        report.title = "Fabric hotspot detected";
        report.detail = hotspot.hotspot_type + " on " + hotspot.resource_scope;
        report.supporting_artifacts = {"validation_report"};
        return report;
    }

    if (!host_result.execution_result.fabric_report.fallback_reasons.empty()) {
        report.primary_subsystem = "S6";
        report.title = "Fabric fallback triggered";
        report.detail = host_result.execution_result.fabric_report.fallback_reasons.front();
        report.supporting_artifacts = {"validation_report"};
        return report;
    }

    report.primary_subsystem = "S7";
    report.title = "No dominant bottleneck isolated";
    report.detail =
        "Use the validation report and execution envelope to inspect the bounded host path.";
    report.supporting_artifacts = {"execution_envelope", "validation_report"};
    return report;
}

} // namespace wind_tunnel

using wind_tunnel::range_label;

std::string to_json(const ResolvedFidelityProfile &profile) {
    std::ostringstream out;
    out << "{" << "\"range_label\":\"" << escape_json_string(profile.range_label) << "\","
        << "\"has_downgrades\":" << (profile.has_downgrades ? "true" : "false") << ","
        << "\"has_fallbacks\":" << (profile.has_fallbacks ? "true" : "false") << ","
        << "\"has_not_covered\":" << (profile.has_not_covered ? "true" : "false") << ","
        << "\"has_expected_absence\":" << (profile.has_expected_absence ? "true" : "false") << ","
        << "\"claim_scope_summary\":\"" << escape_json_string(profile.claim_scope_summary) << "\","
        << "\"entries\":[";
    for (size_t i = 0; i < profile.entries.size(); ++i) {
        const auto &entry = profile.entries[i];
        if (i > 0) {
            out << ",";
        }
        out << "{" << "\"subsystem\":\"" << escape_json_string(entry.subsystem) << "\","
            << "\"requested_fidelity\":\"" << escape_json_string(entry.requested_fidelity) << "\","
            << "\"actual_fidelity\":\"" << escape_json_string(entry.actual_fidelity) << "\","
            << "\"resolution\":\"" << escape_json_string(entry.resolution) << "\","
            << "\"state\":\"" << escape_json_string(entry.state) << "\","
            << "\"downgraded\":" << (entry.downgraded ? "true" : "false") << ","
            << "\"fallback\":" << (entry.fallback ? "true" : "false") << ","
            << "\"not_covered\":" << (entry.not_covered ? "true" : "false") << ","
            << "\"expected_absence\":" << (entry.expected_absence ? "true" : "false") << ","
            << "\"claim_scope_impact\":\"" << escape_json_string(entry.claim_scope_impact) << "\","
            << "\"detail\":\"" << escape_json_string(entry.detail) << "\"" << "}";
    }
    out << "]" << "}";
    return out.str();
}

std::string to_json(const MultiGranularityProfile &profile) {
    std::ostringstream out;
    out << "{" << "\"requested_tier\":\"" << escape_json_string(profile.requested_tier) << "\","
        << "\"capability_registry\":{" << "\"registry_version\":\""
        << escape_json_string(profile.capability_registry_version) << "\"," << "\"entries\":[";
    for (size_t i = 0; i < profile.capability_registry.size(); ++i) {
        const auto &entry = profile.capability_registry[i];
        if (i > 0) {
            out << ",";
        }
        out << "{" << "\"subsystem\":\"" << escape_json_string(entry.subsystem) << "\","
            << "\"subsystem_name\":\"" << escape_json_string(entry.subsystem_name) << "\","
            << "\"analytical_capability\":\"" << escape_json_string(entry.analytical_capability)
            << "\"," << "\"des_capability\":\"" << escape_json_string(entry.des_capability) << "\","
            << "\"cycle_capability\":\"" << escape_json_string(entry.cycle_capability) << "\","
            << "\"des_contract_role\":\"" << escape_json_string(entry.des_contract_role) << "\","
            << "\"des_required_for_host_contract\":"
            << (entry.des_required_for_host_contract ? "true" : "false") << "}";
    }
    out << "]}," << "\"requested_tier_state\":\""
        << escape_json_string(profile.requested_tier_state) << "\"," << "\"unsupported_reason\":\""
        << escape_json_string(profile.unsupported_reason) << "\"," << "\"des_completion_state\":\""
        << escape_json_string(profile.des_completion_state) << "\"," << "\"des_contract_state\":\""
        << escape_json_string(profile.des_contract_state) << "\","
        << "\"des_required_subsystem_count\":" << profile.des_required_subsystem_count << ","
        << "\"des_satisfied_subsystem_count\":" << profile.des_satisfied_subsystem_count << ","
        << "\"des_contract_gaps\":[";
    for (size_t gap_index = 0; gap_index < profile.des_contract_gaps.size(); ++gap_index) {
        if (gap_index > 0) {
            out << ",";
        }
        out << "\"" << escape_json_string(profile.des_contract_gaps[gap_index]) << "\"";
    }
    out << "]," << "\"has_des_gap\":" << (profile.has_des_gap ? "true" : "false") << ","
        << "\"has_cycle_gap\":" << (profile.has_cycle_gap ? "true" : "false") << ","
        << "\"summary\":\"" << escape_json_string(profile.summary) << "\"," << "\"entries\":[";
    for (size_t i = 0; i < profile.entries.size(); ++i) {
        const auto &entry = profile.entries[i];
        if (i > 0) {
            out << ",";
        }
        out << "{" << "\"subsystem\":\"" << escape_json_string(entry.subsystem) << "\","
            << "\"subsystem_name\":\"" << escape_json_string(entry.subsystem_name) << "\","
            << "\"analytical_status\":\"" << escape_json_string(entry.analytical_status) << "\","
            << "\"des_status\":\"" << escape_json_string(entry.des_status) << "\","
            << "\"cycle_status\":\"" << escape_json_string(entry.cycle_status) << "\","
            << "\"effective_tier\":\"" << escape_json_string(entry.effective_tier) << "\","
            << "\"evidence\":\"" << escape_json_string(entry.evidence) << "\"," << "\"gap\":\""
            << escape_json_string(entry.gap) << "\"" << "}";
    }
    out << "]" << "}";
    return out.str();
}

std::string to_json(const BottleneckReport &report) {
    std::ostringstream out;
    out << "{" << "\"primary_subsystem\":\"" << escape_json_string(report.primary_subsystem)
        << "\"," << "\"title\":\"" << escape_json_string(report.title) << "\"," << "\"detail\":\""
        << escape_json_string(report.detail) << "\"," << "\"supporting_artifacts\":[";
    for (size_t i = 0; i < report.supporting_artifacts.size(); ++i) {
        if (i > 0) {
            out << ",";
        }
        out << "\"" << escape_json_string(report.supporting_artifacts[i]) << "\"";
    }
    out << "]" << "}";
    return out.str();
}

} // namespace TileSim::Core
