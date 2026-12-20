#ifndef TILESIM_CORE_WIND_TUNNEL_H
#define TILESIM_CORE_WIND_TUNNEL_H

#include "Core/LayerAdapters.h"
#include "Core/PartitionedDesCheckpointArchive.h"

#include <string>
#include <vector>

namespace TileSim {
namespace Core {

enum class WindTunnelCaptureMode { SummaryOnly, Standard, DebugFull };

struct WindTunnelArtifactRequest {
    bool runtime_event_trace = false;
    bool runtime_event_summary = false;
    bool runtime_request_summaries = false;
    bool runtime_analysis = false;
    bool metrics_report = false;
    bool tail_cause_chain_report = false;
    bool request_attribution = false;
    bool execution_replay = false;
    bool execution_envelope = false;
    bool validation_report = false;
    bool design_space_report = false;
    bool run_bound_des_evidence = false;
    bool optional_run_bound_des_evidence = false;
};

struct WindTunnelRunRequest {
    std::string run_id;
    ExecutionMode mode = ExecutionMode::Dev;
    SubsystemId from_subsystem = SubsystemId::S5;
    SubsystemId to_subsystem = SubsystemId::S6;
    std::string trace_path;
    std::string trace_content;
    std::string topology_path;
    std::string trace_kind;
    std::string source_mode;
    std::string calibration_level;
    std::string claim_scope;
    std::string fidelity_policy = "default";
    std::string fallback_policy = "fail";
    std::string design_space_candidate_manifest_path;
    std::string execution_partition_path;
    std::string execution_partition_content;
    std::string iteration_event_content;
    std::string kv_event_content;
    std::string network_event_content;
    std::string trace_package_id;
    std::string trace_package_experiment_id;
    std::string trace_package_physical_run_id;
    std::string trace_package_object_summary_json;
    bool enable_tail_attribution = true;
    bool request_metrics_only = false;
    WindTunnelCaptureMode capture_mode = WindTunnelCaptureMode::SummaryOnly;
    WindTunnelArtifactRequest artifact_request;
};

struct WindTunnelRunSummary {
    std::string run_id;
    std::string trace_name;
    std::string range_label;
    std::string host_path = "S7";
    std::string execution_path = "hosted";
    std::string preferred_entrypoint = "TileSimCLI run --mode dev --from S1 --to S6";
    double end_to_end_latency_us = 0.0;
    uint64_t runtime_event_count = 0;
    size_t fabric_record_count = 0;
    double validation_completeness = 0.0;
    bool has_tail_attribution = false;
};

struct ResolvedFidelityEntry {
    std::string subsystem;
    std::string requested_fidelity;
    std::string actual_fidelity;
    std::string resolution;
    std::string state;
    bool downgraded = false;
    bool fallback = false;
    bool not_covered = false;
    bool expected_absence = false;
    std::string claim_scope_impact;
    std::string detail;
};

struct ResolvedFidelityProfile {
    std::string range_label;
    std::vector<ResolvedFidelityEntry> entries;
    bool has_downgrades = false;
    bool has_fallbacks = false;
    bool has_not_covered = false;
    bool has_expected_absence = false;
    std::string claim_scope_summary;
};

struct DesignSpaceSubsystemAttribution {
    std::string subsystem;
    std::string reason;
    std::string detail;
    double score_ps = 0.0;
};

inline constexpr const char *kDesignSpaceReportSchemaVersion =
    "tilesim.design_space_report.v1";
inline constexpr const char *kTopologyInputSchemaVersion = "tilesim.s6_topology_input.v1";
inline constexpr const char *kExecutionReplaySchemaVersion = "tilesim.execution_replay.v1";

struct DesignSpaceObjective {
    std::string objective_id;
    std::string metric_kind;
    std::string direction;
    double value = 0.0;
    std::string unit;
    std::string availability = "available";
    StructuredEvidenceRef evidence_ref;
};

struct DesignSpaceExecutedS6Knob {
    std::string knob_id;
    std::string subsystem = "S6";
    std::string value_type;
    std::string value;
    std::string unit;
    std::string availability = "available";
    std::string requested_value;
    std::string resolved_value;
    StructuredEvidenceRef source_ref;
    StructuredEvidenceRef evidence_ref;
};

struct DesignSpaceCandidateNavigation {
    std::string navigation_scope = "artifact_record";
    std::string bridge_run_id;
    std::string backend_run_instance_id;
    std::string parent_run_id;
    std::string candidate_id;
    StructuredEvidenceRef record_ref;
};

struct DesignSpaceCandidateReport {
    std::string candidate_id;
    std::string name;
    std::string screening_tier = "Analytical";
    std::string requested_fidelity = "analytical";
    std::string resolved_fidelity = "analytical";
    bool promoted_to_des = false;
    std::string promotion_reason;
    std::string promotion_hint;
    double screening_score = 0.0;
    double projected_ttft_us = 0.0;
    double projected_tpot_us = 0.0;
    double projected_p95_latency_us = 0.0;
    double projected_p99_latency_us = 0.0;
    double projected_throughput_requests_per_second = 0.0;
    std::string metric_source = "candidate_run_instance";
    std::string analytical_run_instance_id;
    std::string des_run_instance_id;
    bool ttft_available = false;
    bool tpot_available = false;
    uint64_t analytical_rank = 0;
    uint64_t final_rank = 0;
    double p95_deterministic_lower_us = 0.0;
    double p95_deterministic_upper_us = 0.0;
    double p99_deterministic_lower_us = 0.0;
    double p99_deterministic_upper_us = 0.0;
    bool has_first_state_divergence = false;
    uint64_t first_state_divergence_index = 0;
    std::string comparison_state_schema;
    std::string stop_reason;
    std::string runtime_scheduler;
    std::string kv_policy;
    std::string device_profile;
    std::string topology_scale;
    uint64_t moe_expert_count = 0;
    std::string moe_placement;
    std::string candidate_provenance;
    std::string validation_lane;
    std::string evidence_tier;
    std::string claim_scope_summary;
    std::string des_refinement_link;
    std::string validation_link;
    std::string metrics_link;
    std::string tail_attribution_link;
    std::vector<DesignSpaceSubsystemAttribution> subsystem_attribution;
    std::vector<StructuredSubjectRef> subject_refs;
    std::vector<StructuredEvidenceRef> evidence_refs;
    DesignSpaceCandidateNavigation navigation;
    std::string pareto_front_id;
    std::string objective_set_id;
    std::string pareto_membership = "not_evaluated";
    std::vector<std::string> dominated_by_candidate_ids;
    std::vector<std::string> dominates_candidate_ids;
    std::string dominance_status = "not_evaluated";
    std::string dominance_reason_code = "missing_objective";
    std::vector<DesignSpaceObjective> objectives;
    std::vector<DesignSpaceExecutedS6Knob> executed_s6_knobs;
};

struct DesignSpaceDisagreementRecord {
    std::string candidate_id;
    uint64_t analytical_rank = 0;
    uint64_t des_rank = 0;
    std::string detail;
};

struct DesignSpaceReport {
    std::string schema_version = kDesignSpaceReportSchemaVersion;
    std::string run_id;
    std::string report_id;
    std::string trace_name;
    std::string host_path = "S9";
    std::string screening_tier = "Analytical";
    std::string design_space_lane = "analytical_screening_with_selective_des_promotion";
    std::string execution_scope = "S6_only";
    std::string candidate_source = "built_in_synthetic";
    std::string candidate_source_mode = "synthetic_trace";
    std::string candidate_calibration_level = "uncalibrated";
    std::string candidate_allowed_claim_scope = "exploratory";
    std::string manifest_id;
    std::string manifest_path;
    std::string manifest_validation_status = "not_applicable";
    std::string manifest_validation_detail;
    std::string validation_lane;
    std::string evidence_tier;
    std::string claim_scope_summary;
    std::string resolved_fidelity_scope_status;
    std::string resolved_fidelity_dominant_resolution;
    std::string resolved_fidelity_dominant_subsystem;
    uint64_t candidate_count = 0;
    uint64_t promoted_candidate_count = 0;
    std::string pareto_front_id;
    std::string objective_set_id;
    std::vector<DesignSpaceCandidateReport> ranking;
    std::vector<DesignSpaceDisagreementRecord> analytical_vs_des_disagreements;
};

struct BottleneckReport {
    std::string primary_subsystem;
    std::string title;
    std::string detail;
    std::vector<std::string> supporting_artifacts;
};

struct MultiGranularityEntry {
    std::string subsystem;
    std::string subsystem_name;
    std::string analytical_status;
    std::string des_status;
    std::string cycle_status;
    std::string effective_tier;
    std::string evidence;
    std::string gap;
};

struct MultiGranularityCapabilityEntry {
    std::string subsystem;
    std::string subsystem_name;
    std::string analytical_capability;
    std::string des_capability;
    std::string cycle_capability;
    std::string des_contract_role;
    bool des_required_for_host_contract = false;
};

struct MultiGranularityProfile {
    std::string requested_tier = "analytical";
    std::string capability_registry_version = "multi_granularity.capability.v1alpha1";
    std::string requested_tier_state = "supported";
    std::string unsupported_reason;
    std::string des_completion_state = "not_requested";
    std::string des_contract_state = "not_requested";
    uint64_t des_required_subsystem_count = 0;
    uint64_t des_satisfied_subsystem_count = 0;
    bool has_des_gap = false;
    bool has_cycle_gap = false;
    std::string summary;
    std::vector<std::string> des_contract_gaps;
    std::vector<MultiGranularityCapabilityEntry> capability_registry;
    std::vector<MultiGranularityEntry> entries;
};

struct WindTunnelArtifact {
    std::string artifact_id;
    std::string state = "not_requested";
    std::string evidence_requirement;
    std::string absence_reason;
    std::string detail;
    std::string payload_json;
};

struct WindTunnelRunResult {
    std::string status = "failed";
    std::string error_code;
    std::string cause;
    std::string next_action;
    double completeness = 0.0;
    WindTunnelRunSummary summary;
    ResolvedFidelityProfile resolved_fidelity_profile;
    MultiGranularityProfile multi_granularity_profile;
    BottleneckReport bottleneck_report;
    DesignSpaceReport design_space_report;
    std::vector<WindTunnelArtifact> partial_artifacts;
    std::string primary_report_json;
};

struct WindTunnelArtifactOutput {
    std::string runtime_event_trace_path;
    std::string runtime_event_summary_path;
    std::string runtime_request_summaries_path;
    std::string runtime_analysis_path;
    std::string metrics_report_path;
    std::string tail_cause_chain_report_path;
    std::string request_attribution_path;
    std::string execution_replay_path;
    std::string execution_envelope_path;
    std::string validation_report_path;
    std::string design_space_report_path;
    std::string run_bound_des_evidence_path;
};

inline constexpr const char *kRunBoundDesEvidenceSchemaVersion =
    "tilesim.s7_run_bound_des_evidence.v1";

struct RunBoundCheckpointMetadata {
    std::string archive_schema_identity;
    std::string archive_digest;
    std::string partition_configuration_digest;
    uint64_t checkpoint_logical_time_ps = 0;
    uint64_t committed_event_count = 0;
    uint64_t pending_event_count = 0;
    uint64_t completed_identity_count = 0;
    uint64_t subject_version_count = 0;
    TraceProvenance provenance;
    std::string payload_availability = "not_exposed";
};

struct RunBoundDesEvidence {
    std::string schema_version = kRunBoundDesEvidenceSchemaVersion;
    std::string run_id;
    std::string requested_fidelity;
    std::string resolved_fidelity;
    std::string execution_mode;
    std::string fallback_policy;
    bool fallback_used = false;
    std::string fallback_reason;
    TraceProvenance provenance;
    PartitionedDesStateSummary state_summary;
    PartitionedDesDifferential differential;
    std::vector<PartitionedDesStreamRecord> stream_records;
    RunBoundCheckpointMetadata checkpoint;
};

class WindTunnelRunner {
  public:
    WindTunnelRunResult run(const WindTunnelRunRequest &request) const;
};

bool write_wind_tunnel_artifacts(const WindTunnelRunResult &result,
                                 const WindTunnelArtifactOutput &output,
                                 std::string *error_message = nullptr);

std::string to_json(const WindTunnelRunSummary &summary);
std::string to_json(const ResolvedFidelityProfile &profile);
std::string to_json(const MultiGranularityProfile &profile);
std::string to_json(const BottleneckReport &report);
std::string to_json(const DesignSpaceReport &report);
std::string to_json(const WindTunnelRunResult &result);
std::string to_json(const S7ExecutionEnvelope &envelope);
std::string to_json(const ValidationReport &report);
std::string to_json(const RunBoundDesEvidence &evidence);

ContractResult validate_run_bound_des_evidence(const RunBoundDesEvidence &evidence);
ContractResult validate_f6b_contract_set(const MetricsReport &metrics,
                                         const TailCauseChainReport *tail,
                                         const S7ExecutionEnvelope &envelope,
                                         const ValidationReport &validation,
                                         const RunBoundDesEvidence *run_bound_des,
                                         const WindTunnelRunSummary &summary,
                                         const SubsystemExecutionResult &execution_result);
ContractResult
validate_f7_contract_set(const DesignSpaceReport &design_space, const MetricsReport &metrics,
                         const S7ExecutionEnvelope &envelope, const ValidationReport &validation,
                         const WindTunnelRunSummary &summary, const Fabric::TopologySpec &topology,
                         const SubsystemExecutionResult &execution_result);

} // namespace Core
} // namespace TileSim

#endif // TILESIM_CORE_WIND_TUNNEL_H
