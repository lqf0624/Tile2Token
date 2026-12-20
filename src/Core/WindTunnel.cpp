#include "WindTunnelInternal.h"
#include "Core/TextSupport.h"
#include "Core/TraceKindDetection.h"
#include "Core/TraceIterationEvents.h"

#include <algorithm>
#include <array>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace TileSim::Core {

using wind_tunnel::append_fidelity_scope_evidence;
using wind_tunnel::apply_trace_provenance_overrides;
using wind_tunnel::artifact_absence_reason;
using wind_tunnel::artifact_evidence_requirement;
using wind_tunnel::bind_f6b_contracts;
using wind_tunnel::bind_metrics_topology_domains;
using wind_tunnel::build_bottleneck_report;
using wind_tunnel::build_design_space_report;
using wind_tunnel::build_multi_granularity_profile;
using wind_tunnel::build_resolved_fidelity_profile;
using wind_tunnel::ensure_artifact;
using wind_tunnel::execution_replay_to_json;
using wind_tunnel::kRunEvidenceArtifactId;
using wind_tunnel::make_run_bound_des_partitions;
using wind_tunnel::populate_metrics_resolution_control;
using wind_tunnel::populate_validation_resolution_control;
using wind_tunnel::range_label;
using wind_tunnel::request_attribution_json;
using wind_tunnel::runtime_analysis_to_json;
using wind_tunnel::runtime_event_summary_to_json;
using wind_tunnel::runtime_event_trace_to_json;
using wind_tunnel::runtime_request_summaries_to_json;

namespace {

bool boundary_expects_runtime_trace(const SimulationRange &range) {
    return range.from_subsystem == SubsystemId::S0 || range.from_subsystem == SubsystemId::S1;
}

void populate_artifact(WindTunnelRunResult &result, const std::string &artifact_id,
                       const bool requested, const std::string &state, const std::string &detail,
                       const std::string &payload_json = "") {
    if (!requested) {
        return;
    }

    WindTunnelArtifact &artifact = ensure_artifact(result, artifact_id);
    artifact.state = state;
    artifact.evidence_requirement = artifact_evidence_requirement(artifact_id);
    artifact.absence_reason = artifact_absence_reason(state);
    artifact.detail = detail;
    artifact.payload_json = payload_json;
}

SubsystemExecutionRequest load_execution_request(const WindTunnelRunRequest &request) {
    SimulationRange range;
    range.mode = request.mode;
    range.from_subsystem = request.from_subsystem;
    range.to_subsystem = request.to_subsystem;
    range.entry_trace = request.trace_path;
    range.topology_profile = request.topology_path;
    range.fidelity_policy = request.fidelity_policy;
    range.fallback_policy = request.fallback_policy;

    if (!is_valid_range(range)) {
        throw std::invalid_argument("invalid range " + to_string(request.from_subsystem) + " -> " +
                                    to_string(request.to_subsystem));
    }
    if (request.trace_path.empty() || request.topology_path.empty()) {
        throw std::invalid_argument("run mode requires both trace_path and topology_path");
    }
    std::string trace_input_path = request.trace_path;
    std::unique_ptr<ScopedInMemoryTextFile> trace_snapshot;
    if (!request.trace_content.empty()) {
        trace_snapshot = std::make_unique<ScopedInMemoryTextFile>(request.trace_content);
        trace_input_path = trace_snapshot->path();
    }

    TraceLoader loader;
    SubsystemExecutionRequest execution_request;
    execution_request.range = range;
    execution_request.requested_fidelity_tier = fidelity_tier_from_string(request.fidelity_policy);
    execution_request.topology = loader.load_topology_spec(request.topology_path);
    if (!request.execution_partition_path.empty() && !request.execution_partition_content.empty())
        throw std::invalid_argument("PARTITION_PROGRAM_AMBIGUOUS_INPUT");
    if (!request.execution_partition_path.empty() || !request.execution_partition_content.empty()) {
        if (!request.design_space_candidate_manifest_path.empty())
            throw std::invalid_argument("PARTITION_PROGRAM_DSE_UNSUPPORTED");
        execution_request.execution_partition_program = request.execution_partition_content.empty()
                                                            ? read_text_file_or_throw(request.execution_partition_path)
                                                            : request.execution_partition_content;
        if (execution_request.execution_partition_program.empty())
            throw std::invalid_argument("PARTITION_PROGRAM_EMPTY");
    }
    execution_request.kv_event_program = request.kv_event_content;
    execution_request.network_event_program = request.network_event_content;
    if ((!execution_request.kv_event_program.empty() ||
         !execution_request.network_event_program.empty()) &&
        execution_request.execution_partition_program.empty())
        throw std::invalid_argument("TRACE_RESOURCE_EVENTS_REQUIRE_EXECUTION_PARTITIONS");

    if (range.from_subsystem == SubsystemId::S0) {
        execution_request.s0_trace =
            loader.load_s0_workload_trace(trace_input_path, &execution_request.trace_provenance);
        execution_request.trace_provenance.trace_kind = "s0_workload";
    } else if (range.from_subsystem == SubsystemId::S1) {
        execution_request.s1_trace =
            loader.load_s1_runtime_trace(trace_input_path, &execution_request.trace_provenance);
        execution_request.trace_provenance.trace_kind = "s1_runtime";
    } else if (range.from_subsystem == SubsystemId::S5) {
        execution_request.s5_trace = loader.load_s5_collective_trace(
            trace_input_path, &execution_request.trace_provenance);
        if (execution_request.trace_provenance.trace_kind.empty()) {
            execution_request.trace_provenance.trace_kind = "s5_collective";
        }
    } else if (range.from_subsystem == SubsystemId::S3) {
        execution_request.s3_trace =
            loader.load_s3_memory_trace(trace_input_path, &execution_request.trace_provenance);
        execution_request.trace_provenance.trace_kind = "s3_memory";
    } else if (range.from_subsystem == SubsystemId::S4) {
        execution_request.s4_trace =
            loader.load_s4_device_trace(trace_input_path, &execution_request.trace_provenance);
        execution_request.trace_provenance.trace_kind = "s4_device";
    } else if (range.from_subsystem == SubsystemId::S2) {
        const std::string normalized_trace_kind = normalize_s2_trace_kind_arg(request.trace_kind);
        if (normalized_trace_kind.empty()) {
            throw std::invalid_argument(
                "invalid trace_kind for S2; use execution, kernel, or auto");
        }
        const std::string resolved_trace_kind =
            normalized_trace_kind == "auto" ? infer_s2_trace_kind_from_content(trace_input_path)
                                            : normalized_trace_kind;
        if (resolved_trace_kind == "s2_kernel") {
            execution_request.s2_kernel_trace = loader.load_s2_kernel_trace(
                trace_input_path, &execution_request.trace_provenance);
        } else {
            execution_request.s2_trace = loader.load_s2_execution_trace(
                trace_input_path, &execution_request.trace_provenance);
        }
        execution_request.trace_provenance.trace_kind = resolved_trace_kind;
    } else {
        throw std::invalid_argument(
            "only S0->S6, S1->S6, S2->S6, S3->S6, S4->S6, and S5->S6 are implemented currently");
    }

    if (execution_request.trace_provenance.source_id.empty()) {
        execution_request.trace_provenance.source_id = request.trace_path;
    }
    if (execution_request.trace_provenance.generation_path.empty()) {
        execution_request.trace_provenance.generation_path = "wind_tunnel_runner";
    }
    if (execution_request.trace_provenance.capture_or_generation_time.empty()) {
        execution_request.trace_provenance.capture_or_generation_time = "not_recorded";
    }
    if (execution_request.trace_provenance.upstream_tooling.empty()) {
        execution_request.trace_provenance.upstream_tooling = "TileSim WindTunnelRunner";
    }
    if (!apply_trace_provenance_overrides(execution_request.trace_provenance, range.mode,
                                          request.source_mode, request.calibration_level,
                                          request.claim_scope)) {
        throw std::invalid_argument("invalid provenance arguments; use known source_mode, "
                                    "calibration_level, and claim_scope values");
    }
    if (!request.iteration_event_content.empty()) {
        if (range.from_subsystem != SubsystemId::S0)
            throw std::invalid_argument("iteration events require a workload entry");
        const auto events = parse_trace_iteration_events(request.iteration_event_content);
        if (events.evidence.source_mode != to_string(execution_request.trace_provenance.source_mode) ||
            events.evidence.source_id != execution_request.trace_provenance.source_id ||
            events.evidence.calibration_level !=
                to_string(execution_request.trace_provenance.calibration_level) ||
            events.evidence.allowed_claim_scope !=
                to_string(execution_request.trace_provenance.allowed_claim_scope))
            throw std::invalid_argument("iteration event provenance conflicts with workload entry");
        auto &replay = execution_request.s0_trace.runtime_replay;
        if (replay.enabled() && runtime_replay_json(replay) != runtime_replay_json(events.replay))
            throw std::invalid_argument("iteration events conflict with executable runtime replay");
        replay = events.replay;
        execution_request.iteration_event_program = request.iteration_event_content;
    }
    return execution_request;
}

std::string unavailable_artifact_next_action(const SubsystemId from_subsystem) {
    if (from_subsystem == SubsystemId::S0 || from_subsystem == SubsystemId::S1) {
        return "Inspect the validation report to see why the runtime-backed artifact was not "
               "produced.";
    }
    return "Drop the runtime-only artifact request, or rerun from S0/S1 if you need runtime-backed "
           "evidence.";
}

} // namespace

WindTunnelRunResult WindTunnelRunner::run(const WindTunnelRunRequest &request) const {
    WindTunnelRunResult result;
    result.summary.range_label = range_label(request.from_subsystem, request.to_subsystem);

    try {
        const SubsystemExecutionRequest execution_request = load_execution_request(request);

        // Public contract -> host execution -> bounded artifacts.
        S7HostRequest host_request;
        host_request.execution_request = execution_request;
        host_request.enable_tail_attribution = request.enable_tail_attribution;
        host_request.enable_request_attribution = request.artifact_request.request_attribution;
        host_request.enable_execution_replay = request.artifact_request.execution_replay;
        host_request.request_metrics_only = request.request_metrics_only;
        host_request.enable_event_log = request.capture_mode != WindTunnelCaptureMode::SummaryOnly;

        S7Host host;
        const S7HostResult host_result = host.execute(host_request);
        const auto &resource_result = host_result.resource_semantic_report.result;
        if (!resource_result.succeeded() && !resource_result.errors.empty()) {
            const auto &error = resource_result.errors.front();
            if (error.code == "RESOURCE_FABRIC_EXECUTION_FAILED" &&
                error.field_path.find(":route_unavailable") != std::string::npos) {
                throw std::runtime_error("route_unavailable: " + error.field_path);
            }
        }

        result.summary.trace_name = host_result.execution_envelope.trace_name.empty()
                                        ? execution_request.trace_provenance.source_id
                                        : host_result.execution_envelope.trace_name;
        result.summary.range_label = host_result.execution_envelope.range_label.empty()
                                         ? result.summary.range_label
                                         : host_result.execution_envelope.range_label;
        result.summary.host_path = host_result.host_path.empty() ? "S7" : host_result.host_path;
        result.summary.execution_path = "hosted";
        result.summary.end_to_end_latency_us =
            host_result.execution_result.fabric_report.end_to_end_latency_us;
        result.summary.runtime_event_count =
            host_result.execution_result.runtime_event_summary.total_events;
        result.summary.fabric_record_count =
            host_result.execution_result.fabric_report.timeline.size();
        result.summary.validation_completeness = host_result.validation_report.completeness;
        result.summary.has_tail_attribution = host_result.has_tail_cause_chain_report;
        const std::string run_id =
            request.run_id.empty()
                ? "run-cli::" +
                      (host_result.execution_envelope.envelope_id.empty()
                           ? result.summary.range_label
                           : host_result.execution_envelope.envelope_id)
                : request.run_id;
        result.summary.run_id = run_id;
        result.completeness = host_result.validation_report.completeness;
        result.resolved_fidelity_profile = build_resolved_fidelity_profile(request, host_result);
        result.multi_granularity_profile = build_multi_granularity_profile(request, host_result);
        result.bottleneck_report = build_bottleneck_report(host_result);

        MetricsReport metrics_report = host_result.metrics_report;
        ValidationReport validation_report = host_result.validation_report;
        S7ExecutionEnvelope execution_envelope = host_result.execution_envelope;
        execution_envelope.trace_package_id = request.trace_package_id;
        execution_envelope.trace_package_experiment_id = request.trace_package_experiment_id;
        execution_envelope.trace_package_physical_run_id = request.trace_package_physical_run_id;
        execution_envelope.trace_package_object_summary_json =
            request.trace_package_object_summary_json;
        if (!host_result.has_metrics_report) {
            // Keep the internal F6B contract placeholder bound to the execution provenance. The
            // artifact remains absent and is never serialized for boundaries without metrics.
            metrics_report.trace_provenance = execution_request.trace_provenance;
        }
        metrics_report.run_id = run_id;
        validation_report.run_id = run_id;
        execution_envelope.run_id = run_id;
        bind_metrics_topology_domains(run_id, execution_request.topology, metrics_report);
        metrics_report.requested_tier = result.multi_granularity_profile.requested_tier;
        metrics_report.requested_tier_state = result.multi_granularity_profile.requested_tier_state;
        metrics_report.unsupported_reason = result.multi_granularity_profile.unsupported_reason;
        metrics_report.capability_registry_version =
            result.multi_granularity_profile.capability_registry_version;
        metrics_report.capability_registry_entry_count =
            result.multi_granularity_profile.capability_registry.size();
        metrics_report.des_required_capability_count =
            std::count_if(result.multi_granularity_profile.capability_registry.begin(),
                          result.multi_granularity_profile.capability_registry.end(),
                          [](const MultiGranularityCapabilityEntry &entry) {
                              return entry.des_required_for_host_contract;
                          });
        metrics_report.des_contract_state = result.multi_granularity_profile.des_contract_state;
        metrics_report.des_required_subsystem_count =
            result.multi_granularity_profile.des_required_subsystem_count;
        metrics_report.des_satisfied_subsystem_count =
            result.multi_granularity_profile.des_satisfied_subsystem_count;
        metrics_report.des_contract_gaps = result.multi_granularity_profile.des_contract_gaps;
        populate_metrics_resolution_control(metrics_report, result.resolved_fidelity_profile);
        validation_report.des_contract_state = result.multi_granularity_profile.des_contract_state;
        validation_report.des_required_subsystem_count =
            result.multi_granularity_profile.des_required_subsystem_count;
        validation_report.des_satisfied_subsystem_count =
            result.multi_granularity_profile.des_satisfied_subsystem_count;
        validation_report.des_contract_gaps = result.multi_granularity_profile.des_contract_gaps;
        populate_validation_resolution_control(validation_report, result.resolved_fidelity_profile);
        if (result.resolved_fidelity_profile.has_fallbacks ||
            result.resolved_fidelity_profile.has_downgrades ||
            result.resolved_fidelity_profile.has_not_covered) {
            ValidationCheck resolution_check;
            resolution_check.check_id = "resolved_fidelity_scope";
            resolution_check.subsystem = "校准与验证";
            resolution_check.status =
                result.resolved_fidelity_profile.has_not_covered ? "fail" : "partial";
            resolution_check.detail = result.resolved_fidelity_profile.claim_scope_summary;
            validation_report.checks.push_back(resolution_check);
            validation_report.benchmark_manifests.push_back(
                "calibration-gate:resolved_fidelity_scope:" + resolution_check.status + ":" +
                validation_report.resolution_dominant_resolution + ":" +
                validation_report.resolution_dominant_subsystem);
        }
        if (result.multi_granularity_profile.requested_tier == "des") {
            ValidationCheck des_contract_check;
            des_contract_check.check_id = "des_contract_verified";
            des_contract_check.subsystem = "统一仿真内核";
            des_contract_check.status =
                result.multi_granularity_profile.des_contract_state == "enforced" ? "pass"
                                                                                  : "partial";
            des_contract_check.detail =
                "DES contract satisfied " +
                std::to_string(result.multi_granularity_profile.des_satisfied_subsystem_count) +
                " of " +
                std::to_string(result.multi_granularity_profile.des_required_subsystem_count) +
                " required modeled subsystem(s).";
            validation_report.checks.push_back(des_contract_check);
            for (const auto &gap : result.multi_granularity_profile.des_contract_gaps) {
                validation_report.open_gaps.push_back("DES contract gap: " + gap);
            }
        }
        TailCauseChainReport tail_cause_chain_report = host_result.tail_cause_chain_report;
        if (host_result.has_tail_cause_chain_report) {
            auto &metric_links = tail_cause_chain_report.metric_evidence_links;
            metric_links.erase(
                std::remove_if(metric_links.begin(), metric_links.end(),
                               [](const std::string &link) {
                                   return link.find("MetricsReport:fidelity_control:") == 0;
                               }),
                metric_links.end());
            tail_cause_chain_report.metric_evidence_links.push_back(
                "MetricsReport:fidelity_control:requested_tier=" + metrics_report.requested_tier +
                ":state=" + metrics_report.requested_tier_state);
            tail_cause_chain_report.metric_evidence_links.push_back(
                "MetricsReport:fidelity_control:des_contract_state=" +
                metrics_report.des_contract_state);
            if (!metrics_report.unsupported_reason.empty()) {
                tail_cause_chain_report.metric_evidence_links.push_back(
                    "MetricsReport:fidelity_control:unsupported_reason=" +
                    metrics_report.unsupported_reason);
            }
            auto &validation_links = tail_cause_chain_report.validation_links;
            validation_links.erase(std::remove_if(validation_links.begin(), validation_links.end(),
                                                  [](const std::string &link) {
                                                      return link.find("ValidationReport:") == 0;
                                                  }),
                                   validation_links.end());
            validation_links.push_back("ValidationReport:" + validation_report.report_id);
            validation_links.push_back(
                "ValidationReport:validation_lane=" + validation_report.validation_lane +
                ":evidence_tier=" + validation_report.evidence_tier);
            if (!validation_report.resolution_dominant_resolution.empty()) {
                validation_links.push_back(
                    "ValidationReport:resolved_fidelity_scope:status=" +
                    (validation_report.resolution_has_not_covered
                         ? std::string("fail")
                         : ((validation_report.resolution_has_fallbacks ||
                             validation_report.resolution_has_downgrades)
                                ? std::string("partial")
                                : std::string("pass"))) +
                    ":dominant=" + validation_report.resolution_dominant_resolution + ":" +
                    validation_report.resolution_dominant_subsystem);
            }
            for (const auto &manifest : validation_report.benchmark_manifests) {
                if (manifest.find("calibration-gate:") == 0 ||
                    manifest.find("held_out_error_budget:") == 0) {
                    validation_links.push_back("ValidationReport:" + manifest);
                }
            }
            append_fidelity_scope_evidence(tail_cause_chain_report,
                                           result.resolved_fidelity_profile);
            S9::apply_tail_attribution_audit(tail_cause_chain_report);
        }

        const bool design_space_execution_requested =
            request.artifact_request.design_space_report ||
            !request.design_space_candidate_manifest_path.empty();
        if (design_space_execution_requested) {
            result.design_space_report = build_design_space_report(
                request, result, metrics_report, validation_report,
                host_result.has_tail_cause_chain_report ? &tail_cause_chain_report : nullptr,
                host_result);
        } else {
            result.design_space_report.run_id = run_id;
            result.design_space_report.trace_name = result.summary.trace_name;
            result.design_space_report.report_id =
                result.summary.trace_name.empty()
                    ? "design-space-report-not-requested"
                    : result.summary.trace_name + "::design-space-not-requested";
            result.design_space_report.candidate_source = "not_executed";
            result.design_space_report.candidate_source_mode = "not_applicable";
            result.design_space_report.candidate_calibration_level = "not_applicable";
            result.design_space_report.candidate_allowed_claim_scope = "not_applicable";
            result.design_space_report.manifest_validation_status = "not_requested";
            result.design_space_report.manifest_validation_detail =
                "Design-space execution was not requested; the primary simulation result is "
                "isolated from candidate exploration.";
            result.design_space_report.validation_lane = "not_executed";
            result.design_space_report.evidence_tier = "not_applicable";
            result.design_space_report.claim_scope_summary =
                "No design-space candidate claim was requested or produced.";
        }
        const bool design_space_manifest_failed =
            design_space_execution_requested &&
            result.design_space_report.manifest_validation_status == "fail";

        if (result.multi_granularity_profile.requested_tier_state == "unsupported") {
            ValidationCheck requested_fidelity_check;
            requested_fidelity_check.check_id = "requested_fidelity_supported";
            requested_fidelity_check.subsystem = "统一仿真内核";
            requested_fidelity_check.status = "fail";
            requested_fidelity_check.detail =
                "Cycle-level simulation is not implemented as a defensible fidelity tier.";
            validation_report.checks.push_back(requested_fidelity_check);
            validation_report.open_gaps.push_back(
                "Unsupported fidelity policy: " +
                result.multi_granularity_profile.unsupported_reason);
        }

        std::optional<RunBoundDesEvidence> run_bound_des_evidence;
        const auto &resources = host_result.resource_semantic_report;
        const bool no_network_work =
            result.multi_granularity_profile.requested_tier == "des" &&
            execution_request.range.to_subsystem == SubsystemId::S6 &&
            host_result.has_resource_semantic_report && resources.result.succeeded() &&
            resources.network_demands.empty() && host_result.execution_result.fabric_report.timeline.empty();
        std::string run_bound_des_absence;
        if (request.artifact_request.run_bound_des_evidence) {
            if (result.multi_granularity_profile.requested_tier != "des") {
                throw std::invalid_argument(
                    "run-bound partitioned DES evidence requires requested DES fidelity");
            }
            if (no_network_work) {
                run_bound_des_absence =
                    "Run-bound partitioned DES evidence is not applicable: the run emitted no network demands.";
            } else if (result.multi_granularity_profile.des_contract_state != "enforced") {
                run_bound_des_absence =
                    "Run-bound partitioned DES evidence requires a complete resolved DES contract.";
            } else if (resources.des_committed_events.empty()) {
                run_bound_des_absence =
                    "Run-bound partitioned DES evidence requires an S7 resource DES event stream.";
            }
            if (!no_network_work && !run_bound_des_absence.empty()) {
                if (!request.artifact_request.optional_run_bound_des_evidence) {
                    throw std::invalid_argument(run_bound_des_absence);
                }
                validation_report.open_gaps.push_back(run_bound_des_absence);
            }
        } else {
            run_bound_des_absence = "Run-bound partitioned DES evidence was not requested for this run.";
        }
        if (request.artifact_request.run_bound_des_evidence && run_bound_des_absence.empty()) {
            SimulationEventIngressBatch replay_events;
            replay_events.records = host_result.resource_semantic_report.des_committed_events;
            DesRunConfiguration replay_configuration;
            replay_configuration.run_id = run_id;
            replay_configuration.attempt_id = kRunEvidenceArtifactId;
            replay_configuration.configuration_digest =
                "f6b-run-bound-v1::" +
                host_result.resource_semantic_report.des_committed_event_digest;
            replay_configuration.max_committed_events = replay_events.records.size() + 1;
            replay_configuration.max_same_time_commits = replay_events.records.size() + 1;

            PartitionedDesConfiguration partitioning;
            partitioning.synchronization_window_ps = 1;
            partitioning.max_stream_records =
                std::min(kPartitionedDesMaxStreamRecords,
                         std::max<size_t>(1, replay_events.records.size()));
            partitioning.fallback_policy = PartitionedDesFallbackPolicy::SingleProcessReference;
            partitioning.provenance = execution_request.trace_provenance;
            partitioning.partitions = make_run_bound_des_partitions(replay_events);

            const PartitionedDesRunResult partitioned =
                PartitionedDesKernel().run(replay_configuration, replay_events, partitioning);
            if (!partitioned.completed()) {
                const std::string detail = partitioned.result.errors.empty()
                                               ? "partitioned DES replay failed"
                                               : partitioned.result.errors.front().message;
                throw std::invalid_argument(detail);
            }
            const auto archive = make_partitioned_des_checkpoint_archive(
                replay_configuration, partitioned.selected_result.checkpoint, partitioning);
            if (!archive.succeeded()) {
                const std::string detail = archive.result.errors.empty()
                                               ? "checkpoint metadata creation failed"
                                               : archive.result.errors.front().message;
                throw std::invalid_argument(detail);
            }

            RunBoundDesEvidence evidence;
            evidence.run_id = run_id;
            evidence.requested_fidelity = "des";
            evidence.resolved_fidelity = "des";
            evidence.execution_mode = to_string(partitioned.execution_mode);
            evidence.fallback_policy = to_string(partitioning.fallback_policy);
            evidence.fallback_used =
                partitioned.execution_mode == PartitionedDesExecutionMode::SingleProcessFallback;
            evidence.fallback_reason = partitioned.fallback_reason;
            evidence.provenance = execution_request.trace_provenance;
            evidence.state_summary = partitioned.state_summary;
            evidence.differential = partitioned.differential;
            evidence.stream_records = partitioned.stream_records;
            evidence.checkpoint.archive_schema_identity = archive.archive.schema_version;
            evidence.checkpoint.archive_digest = archive.archive.archive_digest;
            evidence.checkpoint.partition_configuration_digest =
                archive.archive.partition_configuration_digest;
            evidence.checkpoint.checkpoint_logical_time_ps =
                archive.archive.checkpoint.logical_time_ps;
            evidence.checkpoint.committed_event_count = static_cast<uint64_t>(
                archive.archive.checkpoint.committed_events.size());
            evidence.checkpoint.pending_event_count =
                static_cast<uint64_t>(archive.archive.checkpoint.pending_events.size());
            evidence.checkpoint.completed_identity_count = static_cast<uint64_t>(
                archive.archive.checkpoint.completed_event_ids.size());
            evidence.checkpoint.subject_version_count = static_cast<uint64_t>(
                archive.archive.checkpoint.subject_versions.size());
            evidence.checkpoint.provenance = archive.archive.provenance;
            ContractResult evidence_validation = validate_run_bound_des_evidence(evidence);
            if (!evidence_validation.succeeded()) {
                throw std::invalid_argument(evidence_validation.errors.front().message);
            }
            run_bound_des_evidence = std::move(evidence);
        }

        bind_f6b_contracts(run_id, metrics_report,
                           host_result.has_tail_cause_chain_report ? &tail_cause_chain_report
                                                                   : nullptr,
                           execution_envelope, validation_report,
                           run_bound_des_evidence ? &*run_bound_des_evidence : nullptr);
        const ContractResult f6b_validation = validate_f6b_contract_set(
            metrics_report,
            host_result.has_tail_cause_chain_report ? &tail_cause_chain_report : nullptr,
            execution_envelope, validation_report,
            run_bound_des_evidence ? &*run_bound_des_evidence : nullptr, result.summary,
            host_result.execution_result);
        if (!f6b_validation.succeeded()) {
            throw std::invalid_argument(f6b_validation.errors.front().message);
        }
        if (design_space_execution_requested &&
            result.design_space_report.manifest_validation_status != "fail") {
            const ContractResult f7_validation = validate_f7_contract_set(
                result.design_space_report, metrics_report, execution_envelope, validation_report,
                result.summary, execution_request.topology, host_result.execution_result);
            if (!f7_validation.succeeded()) {
                throw std::invalid_argument(f7_validation.errors.front().message);
            }
        }

        // Compact execution retires fragments. Count the surviving committed
        // device records, never infer a profile hit from the workload.
        const auto runtime_summary = [&]() {
            auto text = runtime_event_summary_to_json(run_id, host_result.execution_result.runtime_event_summary);
            if (!request.artifact_request.runtime_event_summary || !request.request_metrics_only ||
                !host_result.has_resource_semantic_report)
                return text;
            using Key = std::array<std::string, 4>;
            std::map<Key, uint64_t> groups;
            uint64_t total = 0;
            for (const auto &op : host_result.resource_semantic_report.operations) {
                if (op.contract.resource_kind != "device" || op.state != "completed")
                    continue;
                auto attr = [&](const char *name, const char *fallback) {
                    const auto it = op.attributes.find(name);
                    return it == op.attributes.end() || it->second.empty()
                        ? std::string(fallback) : it->second;
                };
                ++groups[{attr("execution_phase", "unknown"), attr("kernel_family", "unreported"),
                          attr("profile_selection", "unreported"), attr("profile_scope_fallback_reason", "")}];
                ++total;
            }
            if (total != host_result.execution_result.device_task_summary.total_tasks)
                throw std::runtime_error("COMPACT_DEVICE_COVERAGE_MISMATCH");
            if (!total) return text;
            std::ostringstream rows;
            rows << R"(,"device_service_counts":[)";
            bool first = true;
            for (const auto &[key, count] : groups) {
                if (!first) rows << ',';
                first = false;
                rows << R"({"phase":")" << escape_json_string(key[0])
                     << R"(","family":")" << escape_json_string(key[1])
                     << R"(","selection":")" << escape_json_string(key[2])
                     << R"(","reason":")" << escape_json_string(key[3])
                     << R"(","count":)" << count << '}';
            }
            text.insert(text.rfind('}'), rows.str() + "]");
            return text;
        };
        const bool expects_runtime_trace = boundary_expects_runtime_trace(execution_request.range);
        populate_artifact(
            result, "runtime_event_trace", request.artifact_request.runtime_event_trace,
            host_result.execution_result.has_runtime_event_trace
                ? "ready"
                : (expects_runtime_trace ? "unavailable" : "expected_absence"),
            host_result.execution_result.has_runtime_event_trace
                ? "Runtime event trace is available."
                : (expects_runtime_trace
                       ? "Runtime event trace is unavailable for this execution range."
                       : "Runtime event trace is not expected for this execution boundary."),
            host_result.execution_result.has_runtime_event_trace
                ? runtime_event_trace_to_json(run_id, host_result.execution_result.runtime_event_trace)
                : "");
        populate_artifact(
            result, "runtime_event_summary", request.artifact_request.runtime_event_summary,
            host_result.execution_result.has_runtime_event_trace
                ? "ready"
                : (expects_runtime_trace ? "unavailable" : "expected_absence"),
            host_result.execution_result.has_runtime_event_trace
                ? "Runtime event summary is available."
                : (expects_runtime_trace
                       ? "Runtime event summary is unavailable for this execution range."
                       : "Runtime event summary is not expected for this execution boundary."),
            host_result.execution_result.has_runtime_event_trace
                ? runtime_summary()
                : "");
        populate_artifact(
            result, "runtime_request_summaries", request.artifact_request.runtime_request_summaries,
            host_result.execution_result.has_runtime_event_trace
                ? "ready"
                : (expects_runtime_trace ? "unavailable" : "expected_absence"),
            host_result.execution_result.has_runtime_event_trace
                ? "Runtime request summaries are available."
                : (expects_runtime_trace
                       ? "Runtime request summaries are unavailable for this execution range."
                       : "Runtime request summaries are not expected for this execution boundary."),
            host_result.execution_result.has_runtime_event_trace
                ? runtime_request_summaries_to_json(
                      run_id, host_result.execution_result.runtime_request_summaries)
                : "");
        populate_artifact(
            result, "runtime_analysis", request.artifact_request.runtime_analysis,
            host_result.execution_result.has_runtime_event_trace
                ? "ready"
                : (expects_runtime_trace ? "unavailable" : "expected_absence"),
            host_result.execution_result.has_runtime_event_trace
                ? "Runtime analysis is available."
                : (expects_runtime_trace
                       ? "Runtime analysis is unavailable for this execution range."
                       : "Runtime analysis is not expected for this execution boundary."),
            host_result.execution_result.has_runtime_event_trace
                ? runtime_analysis_to_json(run_id, host_result.execution_result.runtime_event_trace,
                                           host_result.execution_result.runtime_event_summary,
                                           host_result.execution_result.runtime_request_summaries)
                : "");
        populate_artifact(
            result, "metrics_report", request.artifact_request.metrics_report,
            host_result.has_metrics_report
                ? "ready"
                : (expects_runtime_trace ? "unavailable" : "expected_absence"),
            host_result.has_metrics_report
                ? "Metrics report is available."
                : (expects_runtime_trace
                       ? "Metrics report is unavailable because runtime event evidence is missing."
                       : "Metrics report is not expected for this execution boundary."),
            host_result.has_metrics_report ? TileSim::Core::to_json(metrics_report) : "");
        if (request.artifact_request.metrics_report && host_result.has_metrics_report &&
            !host_result.execution_result.has_runtime_event_trace) {
            WindTunnelArtifact &metrics_artifact = ensure_artifact(result, "metrics_report");
            metrics_artifact.evidence_requirement = "resource_boundary_evidence";
            metrics_artifact.detail = "Resource boundary metrics report is available.";
        }
        const auto request_attributions = request_attribution_json(
            request, host_result, metrics_report, validation_report, run_id);
        populate_artifact(
            result, "request_attribution", request.artifact_request.request_attribution,
            host_result.request_attribution_reports.empty() ? "unavailable" : "ready",
            "Per-request modeled critical paths; shared batch time is not additive resource cost.",
            request_attributions);
        bool has_collective_plan = false;
        if (host_result.has_resource_semantic_report) {
            for (const auto &[collective_id, steps] : host_result.resource_semantic_report.collective_plans) {
                (void)collective_id;
                if (!steps.empty()) {
                    has_collective_plan = true;
                    break;
                }
            }
        }
        const bool has_replay_evidence =
            !host_result.execution_result.fabric_report.timeline.empty() || has_collective_plan;
        populate_artifact(
            result, "execution_replay", request.artifact_request.execution_replay,
            // A requested replay artifact is still emitted for a valid
            // no-path/route-unavailable run.  Its empty canonical arrays are
            // evidence of absence, whereas an unavailable artifact would make
            // the CLI fail before the UI can render that outcome.
            "ready",
            has_replay_evidence
                ? "Canonical replay evidence is available from the executed Fabric timeline and S5 collective state."
                : "Canonical replay artifact is available; this execution reported no Fabric timeline or S5 collective plan.",
            execution_replay_to_json(
                run_id, host_result.execution_result,
                host_result.has_resource_semantic_report
                    ? &host_result.resource_semantic_report
                    : nullptr));
        populate_artifact(
            result, "tail_cause_chain_report", request.artifact_request.tail_cause_chain_report,
            host_result.has_tail_cause_chain_report
                ? "ready"
                : (expects_runtime_trace ? "unavailable" : "expected_absence"),
            host_result.has_tail_cause_chain_report
                ? "Tail cause chain report is available."
                : (expects_runtime_trace
                       ? "Tail attribution was not attached to this host result."
                       : "Tail attribution is not expected for this execution boundary."),
            host_result.has_tail_cause_chain_report
                ? TileSim::Core::to_json(tail_cause_chain_report)
                : "");
        populate_artifact(
            result, "design_space_report", request.artifact_request.design_space_report,
            design_space_manifest_failed
                ? "unavailable"
                : (host_result.has_metrics_report
                       ? "ready"
                       : (expects_runtime_trace ? "unavailable" : "expected_absence")),
            design_space_manifest_failed
                ? result.design_space_report.manifest_validation_detail
                : (host_result.has_metrics_report
                       ? "Design-space report is available."
                       : (expects_runtime_trace ? "Design-space report is unavailable because "
                                                  "metrics and validation evidence are missing."
                                                : "Design-space report is not expected for this "
                                                  "execution boundary.")),
            (host_result.has_metrics_report || design_space_manifest_failed)
                ? TileSim::Core::to_json(result.design_space_report)
                : "");
        populate_artifact(result, "execution_envelope", request.artifact_request.execution_envelope,
                           "ready", "Execution envelope is available.",
                           TileSim::Core::to_json(execution_envelope));
        populate_artifact(result, "validation_report", request.artifact_request.validation_report,
                           "ready", "Validation report is available.",
                           TileSim::Core::to_json(validation_report));
        populate_artifact(
            result, "run_bound_des_evidence", request.artifact_request.run_bound_des_evidence,
            run_bound_des_evidence ? "ready" : "expected_absence",
            run_bound_des_evidence
                ? "Run-bound partitioned DES evidence is available."
                : run_bound_des_absence,
            run_bound_des_evidence ? TileSim::Core::to_json(*run_bound_des_evidence) : "");

        result.status = validation_report.open_gaps.empty() ? "success" : "partial";
        result.error_code.clear();
        result.cause.clear();
        result.next_action.clear();

        for (const auto &artifact : result.partial_artifacts) {
            if (artifact.state == "unavailable") {
                result.status = "partial";
                result.error_code = "artifact_unavailable";
                result.cause = artifact.detail;
                result.next_action = unavailable_artifact_next_action(request.from_subsystem);
                break;
            }
        }

        if (result.status == "partial" && result.error_code.empty() &&
            !validation_report.open_gaps.empty()) {
            result.error_code = "validation_gaps_open";
            result.cause = validation_report.open_gaps.front();
            result.next_action =
                "Use the validation report as bounded evidence, not as held-out validated truth.";
        }
        if (result.multi_granularity_profile.requested_tier_state == "unsupported") {
            result.status = "partial";
            result.error_code = "unsupported_fidelity_policy";
            result.cause =
                "Cycle-level simulation is not implemented as a defensible fidelity tier.";
            result.next_action = "Rerun with --fidelity-policy des or the default analytical "
                                 "policy until cycle hotspot refinement lands.";
        }
        if (design_space_manifest_failed) {
            result.status = "partial";
            result.error_code = "design_space_manifest_invalid";
            result.cause = result.design_space_report.manifest_validation_detail;
            result.next_action = "Fix --design-space-candidates so it contains at least one "
                                 "candidate with a stable candidate_id.";
        }
        if (result.status == "success" && (result.resolved_fidelity_profile.has_fallbacks ||
                                           result.resolved_fidelity_profile.has_downgrades ||
                                           result.resolved_fidelity_profile.has_not_covered)) {
            result.status = "partial";
            result.error_code = "claim_scope_bounded";
            result.cause = result.resolved_fidelity_profile.claim_scope_summary;
            result.next_action = "Inspect resolved_fidelity_profile before making held-out or "
                                 "end-to-end fidelity claims.";
        }
    } catch (const std::exception &ex) {
        const std::string exception_text = ex.what();
        const bool route_unavailable = exception_text.find("route_unavailable") != std::string::npos;
        result.status = "failed";
        result.error_code = route_unavailable ? "route_unavailable" : "range_execution_failed";
        result.cause = exception_text;
        result.next_action = route_unavailable
                                 ? "Provide topology.links connecting the requested endpoints, "
                                   "then rerun the simulation."
                                 : (request.mode == ExecutionMode::Real
                                        ? "Verify the real-mode adapter environment, or rerun in dev mode "
                                          "to keep the wind tunnel path alive."
                                        : "Fix the request inputs, then rerun the wind-tunnel contract.");
    }

    result.primary_report_json = TileSim::Core::to_json(result);
    return result;
}

} // namespace TileSim::Core
