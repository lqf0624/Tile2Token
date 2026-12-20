#include "Core/RuntimeReplay.h"
#include "Core/RequestBoundaryCost.h"
#include "Core/DenseExecutionProfile.h"
#ifndef TILESIM_CORE_SIMULATION_TYPES_H
#define TILESIM_CORE_SIMULATION_TYPES_H

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace TileSim {
namespace Core {

struct ResourceConvergenceReport;
struct ResourceOperationRecord;

inline constexpr const char *kMetricsReportSchemaVersion = "tilesim.metrics_report.v1";
inline constexpr const char *kTailCauseChainReportSchemaVersion =
    "tilesim.tail_cause_chain_report.v1";

struct StructuredSubjectRef {
    std::string kind;
    std::string id;
    std::string request_id;
    std::string phase_id;
    std::string memory_event_id;
    std::string device_task_id;
    std::string collective_id;
    std::string cause_id;
    std::string attribution_id;
    std::string stage_id;
    std::string check_id;
    std::string candidate_id;
    std::string fabric_domain_id;
    std::string objective_id;
    std::string knob_id;
    std::string backend_run_instance_id;
};

struct StructuredEvidenceRef {
    std::string run_id;
    std::string artifact_id;
    std::string schema_identity;
    std::string json_pointer;
    std::string availability = "available";
    StructuredSubjectRef subject;
};

enum class SubsystemId {
    S0 = 0,
    S1 = 1,
    S2 = 2,
    S3 = 3,
    S4 = 4,
    S5 = 5,
    S6 = 6,
    S7 = 7,
    S8 = 8,
    S9 = 9
};

enum class ExecutionMode {
    Dev,
    Real
};

enum class TraceSourceMode {
    Unknown,
    RealTrace,
    SyntheticTrace,
    CompatibilityHarnessTrace
};

enum class CalibrationLevel {
    Unknown,
    Uncalibrated,
    PartiallyCalibrated,
    Calibrated,
    HeldOutValidated
};

enum class AllowedClaimScope {
    Unknown,
    Exploratory,
    Comparative,
    CalibratedPrediction,
    HeldOutValidation
};

enum class FidelityTier {
    Analytical,
    DES,
    Cycle
};

struct TraceProvenance {
    TraceSourceMode source_mode = TraceSourceMode::Unknown;
    CalibrationLevel calibration_level = CalibrationLevel::Unknown;
    AllowedClaimScope allowed_claim_scope = AllowedClaimScope::Unknown;
    std::string source_id;
    std::string generation_path;
    std::string capture_or_generation_time;
    std::string upstream_tooling;
    std::string trace_kind;
    std::vector<std::string> notes;
};

struct SimulationRange {
    SubsystemId from_subsystem = SubsystemId::S6;
    SubsystemId to_subsystem = SubsystemId::S6;
    std::string entry_trace;
    std::string topology_profile;
    std::string fidelity_policy = "default";
    std::string fallback_policy = "fail";
    ExecutionMode mode = ExecutionMode::Dev;
};

struct SubsystemFidelityCapability {
    SubsystemId subsystem = SubsystemId::S0;
    std::string subsystem_name;
    std::string analytical_capability;
    std::string des_capability;
    std::string cycle_capability;
    std::string des_contract_role;
    bool des_required_for_host_contract = false;
};

struct SubsystemFidelityResolution {
    SubsystemId subsystem = SubsystemId::S0;
    FidelityTier requested_tier = FidelityTier::Analytical;
    FidelityTier resolved_tier = FidelityTier::Analytical;
    std::string state = "supported";
    std::string reason;
    bool supported = true;
    bool fail_closed = false;
};

struct RangeFidelityResolution {
    SimulationRange range;
    FidelityTier requested_tier = FidelityTier::Analytical;
    std::string range_label;
    std::vector<SubsystemFidelityResolution> entries;
    uint64_t supported_entry_count = 0;
    uint64_t fail_closed_entry_count = 0;
    uint64_t des_required_capability_count = 0;
    bool has_fail_closed_entries = false;
    std::string dominant_subsystem;
    std::string dominant_reason;
};

bool is_valid_trace_source_mode(const std::string& value);
bool is_valid_calibration_level(const std::string& value);
bool is_valid_claim_scope(const std::string& value);

struct S2CollectiveAnnotation {
    std::string collective_id;
    std::string collective_type;
    std::vector<std::string> participants;
    uint64_t message_size_bytes = 0;
    std::string dependency_node_id;
    std::string execution_phase;
    std::string parallelism_kind;
    std::string execution_group_id;
    int tp_degree = 1;
    std::string request_id;
    // Local KV service pressure. Never multiply collective payload or link load.
    double kv_service_factor = 1.0;
};

struct S2ExecutionNode {
    std::string node_id;
    std::string op_type;
    std::string execution_phase;
    std::string parallelism_kind;
    std::string execution_group_id;
    std::string placement_group_id;
    std::string disaggregation_group_id;
    std::string kv_handoff_id;
    std::vector<std::string> dependencies;
    std::vector<S2CollectiveAnnotation> collectives;
    std::string model_execution_call_id;
    std::string runtime_batch_id;
    std::string runtime_iteration_id;
};

struct S2ExecutionTrace {
    std::string trace_name;
    TraceProvenance trace_provenance;
    std::vector<S2ExecutionNode> nodes;
    std::string runtime_engine_type;
    std::string runtime_engine_semantic_version;
};

struct S3MemoryTraceEvent {
    std::string event_id;
    std::string node_id;
    std::string operation;
    std::string execution_phase;
    std::string parallelism_kind;
    std::string execution_group_id;
    std::string placement_group_id;
    std::string source_placement_group_id;
    std::string destination_placement_group_id;
    std::string disaggregation_group_id;
    std::string handoff_id;
    std::string dependency_event_id;
    uint64_t kv_tokens = 0;
    uint64_t memory_bytes = 0;
    double estimated_latency_us = 0.0;
    uint64_t kv_page_count = 0;
    uint64_t kv_bank_id = 0;
    double kv_pressure_ratio = 0.0;
    double page_contention_ratio = 0.0;
    std::vector<std::string> evicted_request_ids;
};

struct S3MemoryTrace {
    std::string trace_name;
    TraceProvenance trace_provenance;
    std::vector<S3MemoryTraceEvent> events;
};

struct S3MemoryEventSummary {
    uint64_t total_events = 0;
    uint64_t kv_allocation_events = 0;
    uint64_t kv_growth_events = 0;
    uint64_t kv_handoff_events = 0;
    uint64_t kv_eviction_events = 0;
    uint64_t dependency_linked_events = 0;
    uint64_t pressure_signal_events = 0;
    uint64_t page_contention_events = 0;
    uint64_t evicted_request_count = 0;
    uint64_t total_kv_tokens = 0;
    uint64_t total_kv_pages = 0;
    uint64_t total_memory_bytes = 0;
    double total_estimated_latency_us = 0.0;
    double max_kv_pressure_ratio = 0.0;
    double max_page_contention_ratio = 0.0;
    bool has_events = false;
    bool dependencies_ordered = false;
    bool has_pressure_timing_evidence = false;
    bool has_eviction_timing_evidence = false;
    bool has_page_contention_evidence = false;
    bool has_des_event_evidence = false;
};

struct S4DeviceTraceTask {
    std::string task_id;
    std::string node_id;
    std::string operation_type;
    std::string execution_phase;
    std::string parallelism_kind;
    std::string execution_group_id;
    std::string placement_group_id;
    std::string dependency_task_id;
    uint64_t input_bytes = 0;
    double estimated_latency_us = 0.0;
    std::string device_profile;
    std::string stream_id;
    double occupancy_ratio = 0.0;
    double contention_delay_us = 0.0;
};

struct S4DeviceTrace {
    std::string trace_name;
    TraceProvenance trace_provenance;
    std::vector<S4DeviceTraceTask> tasks;
};

struct S4DeviceTaskSummary {
    uint64_t total_tasks = 0;
    uint64_t prefill_tasks = 0;
    uint64_t decode_tasks = 0;
    uint64_t dependency_linked_tasks = 0;
    uint64_t tasks_with_device_profile = 0;
    uint64_t total_input_bytes = 0;
    uint64_t stream_annotated_tasks = 0;
    uint64_t occupancy_signal_tasks = 0;
    uint64_t contention_delay_tasks = 0;
    double total_estimated_latency_us = 0.0;
    double total_contention_delay_us = 0.0;
    double max_occupancy_ratio = 0.0;
    bool has_tasks = false;
    bool dependencies_ordered = false;
    bool has_stream_occupancy_evidence = false;
    bool has_contention_delay_evidence = false;
    bool has_des_task_evidence = false;
};

struct S1RuntimeRequest {
    std::string request_id;
    std::string model_id;
    uint64_t arrival_time_ps = 0;
    std::string phase;
    uint64_t prompt_tokens = 0;
    uint64_t decode_tokens = 0;
    uint64_t kv_tokens = 0;
    int priority_class = 0;
    int tp_degree = 1;
    std::vector<std::string> participants;
    std::string collective_type;
    uint64_t message_size_bytes = 0;
    std::string placement_group_id;
    std::string disaggregation_group_id;
    std::string kv_handoff_id;
    uint64_t prefix_reuse_tokens = 0;
    std::string prefix_source_request_id;
    bool automatic_prefix_cache = false;
    std::vector<uint64_t> prompt_token_ids;
    std::string moe_routing_mode = "not_applicable";
    std::vector<uint64_t> observed_expert_assignments;
    std::string prefill_collective_type;
    std::string decode_collective_type;
    uint64_t prefill_message_size_bytes = 0;
    uint64_t decode_message_size_bytes = 0;
    std::string business_group_id = "";
    std::string burst_id = "";
};

struct S1RuntimePolicyConfig {
    uint64_t kv_capacity_tokens = 0;
    uint64_t initial_kv_tokens = 0;
    uint64_t max_active_requests = 0;
    uint64_t max_batch_size = 0;
    std::string batch_scheduler = "decode_priority";
    std::string runtime_service_profile_id;
    uint64_t runtime_prefill_service_ps = 0, runtime_decode_service_ps = 0;
    uint64_t runtime_prefill_dispatch_ps = 0, runtime_decode_dispatch_ps = 0;
    RequestBoundaryCost request_boundary_cost;
    uint64_t prefill_starvation_threshold_ps = 0;
    uint64_t pd_handoff_delay_ps = 0;
    uint64_t pd_handoff_queue_service_ps = 0;
    uint64_t kv_page_size_tokens = 16;
    double kv_fragmentation_overhead = 0.0;
    double kv_admission_watermark = 1.0;
    std::string pressure_policy = "disabled";
    std::string swap_endpoint;
    uint64_t swap_capacity_bytes = 0;
    bool fabric_backpressure_active = false;
    double fabric_backpressure_delay_us = 0.0;
    double fabric_backpressure_throttle_threshold_us = 0.0;
    uint64_t fabric_backpressure_prefill_batch_limit = 1;
    uint64_t long_context_threshold_tokens = 2048;
    double decode_penalty_per_threshold = 0.10;
    uint64_t chunked_prefill_tokens = 0;
    uint64_t max_batch_tokens = 0;
    bool prefill_decode_separation = false;
};

struct S1RuntimeTrace {
    std::string trace_name;
    TraceProvenance trace_provenance;
    S1RuntimePolicyConfig policy;
    std::vector<S1RuntimeRequest> requests;
    std::string engine_type = "legacy_generic";
    std::string engine_semantic_version = "legacy_generic.v1";
    std::vector<std::string> requested_features;
    TileSim::Core::DenseExecutionProfile dense_execution;
    std::vector<TileSim::Core::RuntimeInterruption> runtime_interruptions;
    TileSim::Core::RuntimeReplayProgram runtime_replay;
};

enum class RuntimeEventKind {
    Arrival,
    Admit,
    BatchIssue,
    DecodeStep,
    KVHandoffReady,
    KVSwapReady,
    MemoryBackpressure,
    FabricBackpressure,
    KVGrow,
    Complete,
    Reject
};

struct S1RuntimeEvent {
    RuntimeEventKind kind = RuntimeEventKind::Arrival;
    std::string request_id;
    std::string batch_id;
    uint64_t event_time_ps = 0;
    uint64_t logical_step = 0;
    uint64_t kv_tokens = 0;
    uint64_t active_requests = 0;
    std::string detail;
    // Explicit membership for batch-wide events; request_id remains the event owner.
    std::vector<std::string> batch_request_ids;
    std::string model_execution_call_id;
    std::string iteration_id;
    std::string resource_operation_id;
    std::string network_demand_id;
    std::string feedback_id;
    std::string event_id;
    // Descriptive lineage from immutable request input, not a scheduling policy.
    std::map<std::string, std::string> request_business_groups = {};
    std::string model_phase = "";
};

struct S1RuntimeEventTrace {
    std::string trace_name;
    std::vector<S1RuntimeEvent> events;
    std::string engine_type = "legacy_generic";
    std::string engine_semantic_version = "legacy_generic.v1";
    bool semantic_profile_applied = false;
};

struct S1RuntimeEventSummary {
    uint64_t total_events = 0;
    uint64_t arrival_events = 0;
    uint64_t admit_events = 0;
    uint64_t reject_events = 0;
    uint64_t batch_issue_events = 0;
    uint64_t decode_step_events = 0;
    uint64_t kv_handoff_ready_events = 0;
    uint64_t kv_swap_ready_events = 0;
    uint64_t memory_backpressure_events = 0;
    uint64_t fabric_backpressure_events = 0;
    uint64_t kv_grow_events = 0;
    uint64_t complete_events = 0;
    uint64_t first_event_time_ps = 0;
    uint64_t last_event_time_ps = 0;
    uint64_t peak_active_requests = 0;
    uint64_t scheduling_decision_events = 0;
    std::map<std::string, uint64_t> reject_reason_counts;
    bool has_events = false;
    bool monotonic_time_order = false;
    bool contiguous_logical_steps = false;
    bool has_des_ordering_evidence = false;
    bool has_memory_pressure_feedback_evidence = false;
    bool has_fabric_backpressure_feedback_evidence = false;
    bool has_fabric_backpressure_policy_recommendation = false;
    std::string fabric_backpressure_recommended_scheduler;
    std::string fabric_backpressure_recommended_action;
    uint64_t fabric_backpressure_recommended_prefill_batch_limit = 0;
    bool has_fabric_backpressure_policy_application = false;
    std::string fabric_backpressure_applied_scheduler;
    std::string fabric_backpressure_applied_first_execution_phase;
    uint64_t fabric_backpressure_applied_s2_node_count = 0;
    bool has_fabric_backpressure_live_window_application = false;
    std::string fabric_backpressure_live_window_scheduler;
    std::string fabric_backpressure_live_window_first_execution_phase;
    uint64_t fabric_backpressure_live_window_s2_node_count = 0;
    uint64_t fabric_backpressure_live_window_fabric_record_count = 0;
};

struct S1RuntimeRequestSummary {
    std::string request_id;
    bool arrived = false;
    bool admitted = false;
    bool rejected = false;
    bool completed = false;
    std::string reject_reason;
    uint64_t arrival_time_ps = 0;
    uint64_t admit_time_ps = 0;
    uint64_t first_batch_issue_time_ps = 0;
    uint64_t first_token_time_ps = 0;
    bool has_first_token_time = false;
    uint64_t kv_handoff_ready_time_ps = 0;
    std::string kv_handoff_id;
    uint64_t completion_time_ps = 0;
    uint64_t batch_issue_count = 0;
    uint64_t decode_step_count = 0;
    uint64_t kv_grow_count = 0;
    uint64_t final_kv_tokens = 0;
};

struct S5CollectiveTracePhase {
    std::string phase_id;
    std::string collective_id;
    std::string collective_type;
    std::string domain_id;
    std::string module_binding;
    uint64_t message_size_bytes = 0;
    std::vector<std::string> participants;
    std::string dependency_phase_id;
    std::string execution_phase;
    std::string parallelism_kind;
    std::string execution_group_id;
    int tp_degree = 1;
    std::string source_node_id;
    std::string dependency_kind = "unspecified";
};

struct S5CollectiveTrace {
    std::string trace_name;
    TraceProvenance trace_provenance;
    std::vector<S5CollectiveTracePhase> phases;
};

struct S5CollectivePhaseSummary {
    uint64_t total_phases = 0;
    uint64_t allgather_phases = 0;
    uint64_t allreduce_phases = 0;
    uint64_t dependency_linked_phases = 0;
    uint64_t multi_participant_phases = 0;
    uint64_t total_message_size_bytes = 0;
    bool has_phases = false;
    bool dependencies_ordered = false;
    bool has_des_phase_evidence = false;
};

struct S2KernelCollectivePlan {
    std::string collective_id;
    std::string collective_type;
    std::vector<std::string> participants;
    uint64_t message_size_bytes = 0;
    std::string launch_group_id;
};

struct S2Kernel {
    std::string kernel_id;
    std::string op_type;
    std::string backend;
    std::string fusion_group_id;
    std::string launch_stream_id;
    std::vector<int64_t> input_shapes;
    std::vector<int64_t> tile_shape;
    int pipeline_stages = 1;
    int num_warps = 1;
    double estimated_latency_us = 0.0;
    std::vector<S2KernelCollectivePlan> collectives;
};

struct S2KernelTrace {
    std::string trace_name;
    TraceProvenance trace_provenance;
    std::string target_profile;
    std::vector<S2Kernel> kernels;
};

// A partition of one parent network-wait interval, not additional latency.
struct NetworkWaitInterval {
    std::string component_code;
    std::string demand_id;
    std::string link_id;
    uint64_t attempt = 0;
    uint64_t start_time_ps = 0;
    uint64_t end_time_ps = 0;
    std::string evidence;
    std::string unresolved_reason;
    std::vector<StructuredEvidenceRef> evidence_refs = {};
};

struct TailCauseChainLink {
    std::string cause_id;
    SubsystemId subsystem = SubsystemId::S1;
    std::string cause_code;
    std::string title;
    std::string evidence;
    uint64_t start_time_ps = 0;
    uint64_t end_time_ps = 0;
    std::vector<StructuredSubjectRef> subject_refs;
    std::vector<StructuredEvidenceRef> evidence_refs;
    std::vector<NetworkWaitInterval> network_intervals = {};
};

struct TailContributingFactor {
    SubsystemId subsystem = SubsystemId::S1;
    std::string factor_code;
    std::string detail;
    double score = 0.0;
};

struct TailAttributionRankRecord {
    std::string attribution_id;
    uint64_t rank = 0;
    SubsystemId subsystem = SubsystemId::S1;
    std::string component_code;
    std::string detail;
    double score_ps = 0.0;
    double share = 0.0;
    std::string evidence_link;
    std::vector<StructuredSubjectRef> subject_refs;
    std::vector<StructuredEvidenceRef> evidence_refs;
};

struct TailCauseChainReport {
    std::string schema_version = kTailCauseChainReportSchemaVersion;
    std::string run_id;
    std::string report_id;
    std::string trace_name;
    TraceProvenance trace_provenance;
    std::string symptom;
    std::string explained_entity_kind;
    std::string explained_entity_id;
    uint64_t observation_start_time_ps = 0;
    uint64_t observation_end_time_ps = 0;
    std::vector<TailCauseChainLink> cause_chain;
    std::vector<TailContributingFactor> contributing_factors;
    std::vector<TailAttributionRankRecord> attribution_ranking;
    std::string attribution_audit_status = "not_evaluated";
    std::string attribution_evidence_tier = "not_evaluated";
    double attribution_score_total_ps = 0.0;
    double attribution_share_sum = 0.0;
    bool attribution_conserved = false;
    bool attribution_propagation_complete = false;
    std::vector<std::string> attribution_audit_issues;
    double confidence = 0.0;
    double completeness = 0.0;
    std::vector<std::string> validation_links;
    std::vector<std::string> metric_evidence_links;
    std::vector<std::string> resource_evidence_links;
    std::vector<std::string> unresolved_gaps;
};

struct RequestMetricsRecord {
    std::string request_id;
    std::string status;
    uint64_t arrival_time_ps = 0;
    uint64_t first_token_time_ps = 0;
    uint64_t completion_time_ps = 0;
    uint64_t ttft_ps = 0;
    uint64_t tpot_ps = 0;
    uint64_t end_to_end_latency_ps = 0;
    uint64_t decode_step_count = 0;
    uint64_t batch_issue_count = 0;
    uint64_t network_wait_ps = 0;
    uint64_t network_backpressure_ps = 0;
    uint64_t kv_wait_ps = 0;
    uint64_t kv_allocation_wait_ps = 0;
    uint64_t kv_pressure_wait_ps = 0;
    uint64_t kv_remote_read_wait_ps = 0;
    uint64_t kv_migration_wait_ps = 0;
    uint64_t kv_pd_handoff_wait_ps = 0;
    uint64_t kv_bytes_read = 0;
    uint64_t kv_bytes_migrated = 0;
    uint64_t kv_eviction_bytes = 0;
    std::string kv_source_identity, kv_destination_identity;
    std::string dominant_kv_wait_reason;
    uint64_t device_wait_ps = 0;
    uint64_t collective_wait_ps = 0;
    uint64_t noncollective_network_wait_ps = 0;
    uint64_t network_wait_overlap_ps = 0;
    std::string dominant_wait_reason;
    std::string device_profile;
    std::string device_profile_selection;
    std::string device_profile_asset_id;
    std::string device_profile_claim_scope;
    std::string network_profile;
    std::string network_profile_selection;
    std::string network_profile_asset_id;
    std::string network_profile_claim_scope;
    bool has_first_token_time = false;
    bool has_ttft_sample = false;
    bool has_tpot_sample = false;
    bool has_end_to_end_latency_sample = false;
};

struct MetricDistributionSummary {
    uint64_t sample_count = 0;
    uint64_t p50_ps = 0;
    uint64_t p95_ps = 0;
    uint64_t p99_ps = 0;
    uint64_t max_ps = 0;
};

struct MetricPercentileSubjectSelection {
    std::string metric_kind;
    uint64_t percentile = 0;
    uint64_t value_ps = 0;
    std::string selection_rule = "nearest_rank_order_statistic";
    std::string selection_semantics = "not_applicable";
    std::string selected_request_id;
    std::vector<std::string> member_request_ids;
    std::vector<StructuredSubjectRef> subject_refs;
};

struct FabricDomainUtilizationRecord {
    std::string domain_id;
    uint64_t record_count = 0;
    // Mean occupied time across the domain's observed service resources.
    uint64_t busy_time_ps = 0;
    uint64_t observation_window_ps = 0;
    double utilization_ratio = 0.0;
    double queue_delay_us = 0.0;
    double congestion_delay_us = 0.0;
    double runtime_us = 0.0;
    double queue_delay_ratio = 0.0;
    double congestion_delay_ratio = 0.0;
    std::vector<StructuredSubjectRef> subject_refs;
    StructuredEvidenceRef topology_domain_ref;
};

struct FabricRequestContributionRecord {
    std::string request_id;
    uint64_t record_count = 0;
    uint64_t busy_time_ps = 0;
    double queue_delay_us = 0.0;
    double congestion_delay_us = 0.0;
    double runtime_us = 0.0;
    double queue_delay_ratio = 0.0;
    double congestion_delay_ratio = 0.0;
    std::string dominant_domain_id;
    std::string dominant_phase_id;
    std::string dominant_collective_id;
    std::string dominant_delay_kind;
    std::string network_profile;
    std::string network_profile_selection;
    std::string network_profile_asset_id;
    std::string network_profile_claim_scope;
};

struct FabricPhaseContributionRecord {
    std::string request_id;
    std::string collective_id;
    std::string phase_id;
    std::string domain_id;
    uint64_t record_count = 0;
    uint64_t busy_time_ps = 0;
    double queue_delay_us = 0.0;
    double congestion_delay_us = 0.0;
    double runtime_us = 0.0;
    double queue_delay_ratio = 0.0;
    double congestion_delay_ratio = 0.0;
    std::string dominant_delay_kind;
    std::string memory_event_id;
    std::string memory_operation;
    std::string memory_match_status;
    double memory_latency_us = 0.0;
    std::string device_task_id;
    std::string device_profile;
    std::string device_profile_selection;
    std::string device_profile_asset_id;
    std::string device_profile_claim_scope;
    std::string device_stream_id;
    std::string device_match_status;
    std::string network_profile;
    std::string network_profile_selection;
    std::string network_profile_asset_id;
    std::string network_profile_claim_scope;
    double device_latency_us = 0.0;
    double device_occupancy_ratio = 0.0;
    double device_contention_delay_us = 0.0;
    std::string resource_convergence_status;
    std::string transfer_kind;
    bool not_s5_collective = false;
    std::string pd_handoff_id;
    std::string pd_disaggregation_group_id;
    std::string pd_source_placement_group_id;
    std::string pd_destination_placement_group_id;
};

struct PDDisaggregationMetricsSummary {
    bool has_handoff_evidence = false;
    uint64_t handoff_record_count = 0;
    uint64_t handoff_busy_time_ps = 0;
    double handoff_latency_us = 0.0;
    double handoff_queue_delay_us = 0.0;
    double handoff_congestion_delay_us = 0.0;
    double handoff_runtime_us = 0.0;
    uint64_t handoff_ready_event_count = 0;
    uint64_t decode_wait_for_handoff_ps = 0;
    uint64_t decode_wait_after_handoff_ps = 0;
    uint64_t max_decode_wait_for_handoff_ps = 0;
    uint64_t max_decode_wait_after_handoff_ps = 0;
    std::string dominant_runtime_handoff_request_id;
    std::string dominant_runtime_handoff_id;
    std::string dominant_handoff_request_id;
    std::string dominant_handoff_phase_id;
    std::string dominant_handoff_domain_id;
    std::string dominant_handoff_id;
    std::string dominant_source_placement_group_id;
    std::string dominant_destination_placement_group_id;
};

struct SystemMetricsInput {
    struct RequestNetworkWaitInterval {
        std::string request_id;
        uint64_t start_time_ps = 0;
        uint64_t end_time_ps = 0;
        bool collective = false;
    };
    bool has_fabric_timeline = false;
    uint64_t fabric_record_count = 0;
    uint64_t active_fabric_domain_count = 0;
    // Sum of capacity-normalized busy time across active Fabric domains.
    uint64_t fabric_busy_time_ps = 0;
    uint64_t fabric_observation_window_ps = 0;
    double fabric_utilization_ratio = 0.0;
    bool has_fabric_backpressure_signal = false;
    uint64_t fabric_backpressure_event_count = 0;
    std::string dominant_fabric_backpressure_domain_id;
    std::string dominant_fabric_backpressure_kind;
    double max_fabric_backpressure_delay_us = 0.0;
    std::vector<FabricDomainUtilizationRecord> fabric_domain_utilization;
    std::vector<FabricRequestContributionRecord> request_fabric_contributions;
    std::vector<FabricPhaseContributionRecord> phase_fabric_contributions;
    // Per-demand causal intervals used for request wall-clock wait attribution.
    // Aggregated phase delay fields remain suitable for resource-time reporting;
    // these intervals prevent parallel flows from being counted repeatedly.
    std::vector<RequestNetworkWaitInterval> request_network_wait_intervals;
    PDDisaggregationMetricsSummary pd_disaggregation;
    // Only explicitly placed, committed device tasks contribute to per-GPU metrics.
    struct DeviceMetricsRecord {
        std::string device_id;
        std::string device_type;
        std::string group_id;
        std::string evidence_state = "no_device_tasks";
        uint64_t task_count = 0;
        uint64_t prefill_task_count = 0;
        uint64_t decode_task_count = 0;
        uint64_t modeled_memory_bytes = 0;
        uint64_t service_time_ps = 0;
        uint64_t active_time_ps = 0;
        uint64_t observation_window_ps = 0;
        double active_time_ratio = 0.0;
    };
    std::vector<DeviceMetricsRecord> device_metrics;
    uint64_t representative_device_task_count = 0;
    uint64_t unmapped_device_task_count = 0;
};

struct ResourceBoundaryEvidenceSummary {
    std::string source_subsystem;
    std::string trace_kind;
    uint64_t evidence_count = 0;
    uint64_t total_bytes = 0;
    uint64_t peak_bytes = 0;
    double total_estimated_latency_us = 0.0;
    double max_estimated_latency_us = 0.0;
    std::string dominant_evidence_id;
    std::string dominant_operation;
    std::string dominant_profile;
};

struct FidelityResolutionRecord {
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

struct MetricsReport {
    std::string schema_version = kMetricsReportSchemaVersion;
    std::string run_id;
    std::string report_id;
    std::string trace_name;
    std::string host_path = "S9";
    std::string metric_scope;
    std::string metric_lane;
    std::string evidence_tier;
    std::string claim_scope_summary;
    TraceProvenance trace_provenance;
    uint64_t observation_start_time_ps = 0;
    uint64_t observation_end_time_ps = 0;
    uint64_t request_count = 0;
    uint64_t completed_request_count = 0;
    uint64_t rejected_request_count = 0;
    double throughput_requests_per_second = 0.0;
    MetricDistributionSummary ttft_distribution;
    MetricDistributionSummary tpot_distribution;
    MetricDistributionSummary end_to_end_latency_distribution;
    SystemMetricsInput system_metrics;
    bool has_resource_boundary_evidence = false;
    ResourceBoundaryEvidenceSummary resource_boundary_evidence;
    bool has_resource_convergence_evidence = false;
    uint64_t resource_collective_phase_count = 0;
    uint64_t resource_converged_request_count = 0;
    uint64_t missing_memory_event_count = 0;
    uint64_t missing_device_task_count = 0;
    std::string resource_convergence_summary;
    std::string requested_tier = "analytical";
    std::string requested_tier_state = "supported";
    std::string unsupported_reason;
    std::string capability_registry_version;
    uint64_t capability_registry_entry_count = 0;
    uint64_t des_required_capability_count = 0;
    std::string resolution_range_label;
    bool resolution_has_downgrades = false;
    bool resolution_has_fallbacks = false;
    bool resolution_has_not_covered = false;
    bool resolution_has_expected_absence = false;
    uint64_t resolution_downgrade_count = 0;
    uint64_t resolution_fallback_count = 0;
    uint64_t resolution_not_covered_count = 0;
    uint64_t resolution_expected_absence_count = 0;
    std::string resolution_dominant_resolution;
    std::string resolution_dominant_subsystem;
    std::string resolution_dominant_detail;
    std::string resolution_claim_scope_summary;
    std::vector<FidelityResolutionRecord> resolution_entries;
    std::string des_contract_state = "not_requested";
    uint64_t des_required_subsystem_count = 0;
    uint64_t des_satisfied_subsystem_count = 0;
    std::vector<std::string> des_contract_gaps;
    std::vector<RequestMetricsRecord> request_metrics;
    std::vector<MetricPercentileSubjectSelection> percentile_subjects;
    std::vector<std::string> boundary_notes;
};

std::string to_string(SubsystemId subsystem);
std::string to_string(ExecutionMode mode);
std::string to_string(RuntimeEventKind kind);
std::string to_string(TraceSourceMode mode);
std::string to_string(CalibrationLevel level);
std::string to_string(AllowedClaimScope scope);
std::string to_string(FidelityTier tier);
FidelityTier fidelity_tier_from_string(const std::string& value);
const std::vector<SubsystemFidelityCapability>& canonical_subsystem_fidelity_capabilities();
const SubsystemFidelityCapability* find_subsystem_fidelity_capability(SubsystemId subsystem);
bool subsystem_supports_fidelity(SubsystemId subsystem, FidelityTier tier);
SubsystemFidelityResolution resolve_subsystem_fidelity(SubsystemId subsystem, FidelityTier requested_tier);
std::string range_label(const SimulationRange& range);
RangeFidelityResolution resolve_range_fidelity(const SimulationRange& range, FidelityTier requested_tier);
S1RuntimeEventSummary summarize(const S1RuntimeEventTrace& trace);
S3MemoryEventSummary summarize(const S3MemoryTrace& trace);
S4DeviceTaskSummary summarize(const S4DeviceTrace& trace);
S5CollectivePhaseSummary summarize(const S5CollectiveTrace& trace);
std::map<std::string, S1RuntimeRequestSummary> summarize_by_request(const S1RuntimeEventTrace& trace);
TailCauseChainReport build_tail_cause_chain_report(
    const S1RuntimeEventTrace& trace,
    const S1RuntimeEventSummary& summary,
    const std::map<std::string, S1RuntimeRequestSummary>& request_summaries,
    const ResourceConvergenceReport* resource_convergence_report = nullptr,
    const MetricsReport* metrics_report = nullptr);
MetricsReport build_metrics_report(
    const S1RuntimeEventTrace& trace,
    const S1RuntimeEventSummary& summary,
    const std::map<std::string, S1RuntimeRequestSummary>& request_summaries,
    const TraceProvenance& provenance = TraceProvenance(),
    const std::string& metric_scope = "",
    bool has_fabric_timeline = false,
    const ResourceConvergenceReport* resource_convergence_report = nullptr,
    const SystemMetricsInput* system_metrics_input = nullptr,
    const std::vector<ResourceOperationRecord>* resource_operations = nullptr);
void populate_metric_percentile_subjects(MetricsReport& report);
MetricsReport build_resource_boundary_metrics_report(
    const S3MemoryTrace& trace,
    const TraceProvenance& provenance = TraceProvenance(),
    const std::string& metric_scope = "");
MetricsReport build_resource_boundary_metrics_report(
    const S4DeviceTrace& trace,
    const TraceProvenance& provenance = TraceProvenance(),
    const std::string& metric_scope = "");
std::string to_json(const TailCauseChainReport& report);
std::string to_json(const MetricsReport& report);
std::string to_json(const StructuredSubjectRef& subject);
std::string to_json(const StructuredEvidenceRef& evidence);
std::string to_json(const TraceProvenance& provenance);
SubsystemId subsystem_id_from_string(const std::string& value);
ExecutionMode execution_mode_from_string(const std::string& value);
TraceSourceMode trace_source_mode_from_string(const std::string& value);
CalibrationLevel calibration_level_from_string(const std::string& value);
AllowedClaimScope allowed_claim_scope_from_string(const std::string& value);
bool is_valid_range(const SimulationRange& range);

} // namespace Core
} // namespace TileSim

#endif // TILESIM_CORE_SIMULATION_TYPES_H
