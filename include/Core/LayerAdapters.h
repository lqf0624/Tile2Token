#ifndef TILESIM_CORE_LAYER_ADAPTERS_H
#define TILESIM_CORE_LAYER_ADAPTERS_H

#include "Core/CycleRefinementContracts.h"
#include "Core/ResourceConvergence.h"
#include "Core/ResourceSemanticContracts.h"
#include "Core/SimulationTypes.h"
#include "Core/UnifiedSimulationEventIngress.h"
#include "S0_Workload/WorkloadModel.h"
#include "S1_Runtime/RuntimeStateMachine.h"
#include "S3_Memory/KVCacheStateMachine.h"
#include "S4_Device/DeviceResourceStateMachine.h"
#include "S4_Device/GpuParticipation.h"
#include "S5_Collective/CollectiveStateMachine.h"
#include "S6_Fabric/ModularFabric.h"

#include <cstddef>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace TileSim {
namespace Core {

uint64_t effective_fabric_runtime_ps(const Fabric::ExecutionRecord &record) noexcept;
uint64_t effective_fabric_busy_time_ps(const Fabric::ExecutionRecord &record) noexcept;
SystemMetricsInput build_system_metrics_input(
    const Fabric::SimulationReport &report,
    const std::map<std::string, S1RuntimeRequestSummary> &runtime_request_summaries);
void attach_device_metrics(SystemMetricsInput &metrics, const Fabric::TopologySpec &topology,
                           const std::vector<ResourceOperationRecord> &operations,
                           uint64_t observation_start_time_ps,
                           uint64_t observation_end_time_ps);

struct SubsystemExecutionRequest {
    SimulationRange range;
    TraceProvenance trace_provenance;
    FidelityTier requested_fidelity_tier = FidelityTier::Analytical;
    Fabric::TopologySpec topology;
    Workload::WorkloadTrace s0_trace;
    S1RuntimeTrace s1_trace;
    S2ExecutionTrace s2_trace;
    S2KernelTrace s2_kernel_trace;
    S3MemoryTrace s3_trace;
    S4DeviceTrace s4_trace;
    S5CollectiveTrace s5_trace;
    bool defer_fabric_execution_to_s7 = false;
    std::string execution_partition_program;
    std::string iteration_event_program;
    std::string kv_event_program;
    std::string network_event_program;
};

struct SubsystemExecutionResult {
    Fabric::SimulationReport fabric_report;
    ResourceConvergenceReport resource_convergence_report;
    RangeFidelityResolution range_fidelity_resolution;
    S1RuntimeEventTrace runtime_event_trace;
    S1RuntimeEventSummary runtime_event_summary;
    S3MemoryEventSummary memory_event_summary;
    S4DeviceTaskSummary device_task_summary;
    S5CollectivePhaseSummary collective_phase_summary;
    std::map<std::string, S1RuntimeRequestSummary> runtime_request_summaries;
    bool has_resource_convergence_report = false;
    bool has_range_fidelity_resolution = false;
    bool has_runtime_event_trace = false;
    bool has_memory_event_summary = false;
    bool has_device_task_summary = false;
    bool has_collective_phase_summary = false;
    bool has_dense_model_execution = false;
    bool has_dense_resource_evidence = false;
    bool has_authoritative_resource_timeline = false;
};

class ISubsystemAdapter {
  public:
    virtual ~ISubsystemAdapter() = default;
    virtual bool supports(const SimulationRange &range) const = 0;
    virtual SubsystemExecutionResult execute(const SubsystemExecutionRequest &request) = 0;

    Fabric::SimulationReport run(const SubsystemExecutionRequest &request) {
        return execute(request).fabric_report;
    }
};

class TraceLoader {
  public:
    Workload::WorkloadTrace load_s0_workload_trace(const std::string &path,
                                                   TraceProvenance *provenance = nullptr) const;
    S1RuntimeTrace load_s1_runtime_trace(const std::string &path,
                                         TraceProvenance *provenance = nullptr) const;
    S2ExecutionTrace load_s2_execution_trace(const std::string &path,
                                             TraceProvenance *provenance = nullptr) const;
    S3MemoryTrace load_s3_memory_trace(const std::string &path,
                                       TraceProvenance *provenance = nullptr) const;
    S4DeviceTrace load_s4_device_trace(const std::string &path,
                                       TraceProvenance *provenance = nullptr) const;
    S2KernelTrace load_s2_kernel_trace(const std::string &path,
                                       TraceProvenance *provenance = nullptr) const;
    S5CollectiveTrace load_s5_collective_trace(const std::string &path,
                                               TraceProvenance *provenance = nullptr) const;
    Fabric::TopologySpec load_topology_spec(const std::string &path) const;
};

S5CollectiveTrace lower_s2_execution_to_s5_trace(const S2ExecutionTrace &trace);

class DevS5ToS6Adapter : public ISubsystemAdapter {
  public:
    bool supports(const SimulationRange &range) const override;
    SubsystemExecutionResult execute(const SubsystemExecutionRequest &request) override;
};

class DevS0ToS6Adapter : public ISubsystemAdapter {
  public:
    bool supports(const SimulationRange &range) const override;
    SubsystemExecutionResult execute(const SubsystemExecutionRequest &request) override;
};

class DevS0ToS1Adapter : public ISubsystemAdapter {
  public:
    bool supports(const SimulationRange &range) const override;
    SubsystemExecutionResult execute(const SubsystemExecutionRequest &request) override;
};

class DevS2ToS6Adapter : public ISubsystemAdapter {
  public:
    bool supports(const SimulationRange &range) const override;
    SubsystemExecutionResult execute(const SubsystemExecutionRequest &request) override;
};

class DevS2ToS5Adapter : public ISubsystemAdapter {
  public:
    bool supports(const SimulationRange &range) const override;
    SubsystemExecutionResult execute(const SubsystemExecutionRequest &request) override;
};

class DevS1ToS6Adapter : public ISubsystemAdapter {
  public:
    bool supports(const SimulationRange &range) const override;
    SubsystemExecutionResult execute(const SubsystemExecutionRequest &request) override;
};

class DevS1ToS2Adapter : public ISubsystemAdapter {
  public:
    bool supports(const SimulationRange &range) const override;
    SubsystemExecutionResult execute(const SubsystemExecutionRequest &request) override;
};

class DevResourceToS6Adapter : public ISubsystemAdapter {
  public:
    bool supports(const SimulationRange &range) const override;
    SubsystemExecutionResult execute(const SubsystemExecutionRequest &request) override;
};

class RealAstraSimAdapter : public ISubsystemAdapter {
  public:
    bool supports(const SimulationRange &range) const override;
    SubsystemExecutionResult execute(const SubsystemExecutionRequest &request) override;

    static bool is_real_mode_available(std::string &reason);
};

class SubsystemAdapterFactory {
  public:
    static std::unique_ptr<ISubsystemAdapter> create(const SimulationRange &range);
};

class RangeExecutor {
  public:
    SubsystemExecutionResult execute(const SubsystemExecutionRequest &request) const;
};

class DenseRuntimeSnapshot;
void save_dense_snapshot_file(const std::shared_ptr<const DenseRuntimeSnapshot> &, const std::string &path,
                              const std::function<void()> &before_publish = {});

struct S7HostRequest {
    SubsystemExecutionRequest execution_request;
    bool enable_tail_attribution = true;
    bool enable_request_attribution = false;
    bool enable_execution_replay = false;
    bool request_metrics_only = false;
    bool enable_event_log = true;
    // Optional in-process Dense owner checkpoint; unrelated to resource idle starts.
    uint64_t dense_stop_time_ps = UINT64_MAX;
    uint64_t dense_max_new_events = UINT64_MAX;
    std::shared_ptr<const DenseRuntimeSnapshot> dense_snapshot;
    std::string dense_snapshot_input_file;
};

inline constexpr const char *kS7ExecutionEnvelopeSchemaVersion =
    "tilesim.s7_execution_envelope.v1";
inline constexpr const char *kValidationReportSchemaVersion =
    "tilesim.validation_report.v1";

struct S7ExecutionEnvelopeStage {
    std::string stage_id;
    std::string subsystem;
    std::string stage_kind;
    std::string detail;
    uint64_t start_time_ps = 0;
    uint64_t end_time_ps = 0;
    std::vector<StructuredSubjectRef> subject_refs;
    std::vector<StructuredEvidenceRef> evidence_refs;
};

struct S7ExecutionEnvelope {
    std::string schema_version = kS7ExecutionEnvelopeSchemaVersion;
    std::string run_id;
    std::string envelope_id;
    std::string trace_name;
    std::string host_path = "S7";
    std::string range_label;
    TraceProvenance trace_provenance;
    // Package identity and normalized-object evidence are carried as an
    // execution-envelope boundary record.  The JSON summary is a frozen
    // snapshot, never a path that a consumer should reopen.
    std::string trace_package_id;
    std::string trace_package_experiment_id;
    std::string trace_package_physical_run_id;
    std::string trace_package_object_summary_json;
    uint64_t start_time_ps = 0;
    uint64_t end_time_ps = 0;
    double end_to_end_latency_us = 0.0;
    uint64_t runtime_event_count = 0;
    uint64_t fabric_record_count = 0;
    bool has_runtime_event_trace = false;
    bool has_tail_cause_chain_report = false;
    std::vector<S7ExecutionEnvelopeStage> stages;
    std::vector<ResourceOperationRecord> partition_operations;
    std::vector<StructuredEvidenceRef> evidence_refs;
    std::vector<std::string> notes;
};

struct ValidationCheck {
    std::string check_id;
    std::string subsystem;
    std::string status;
    std::string detail;
    std::vector<StructuredSubjectRef> subject_refs;
    std::vector<StructuredEvidenceRef> evidence_refs;
};

struct LayerErrorBudgetEntry {
    std::string metric_id;
    std::string subsystem;
    double observed_value = 0.0;
    double expected_value = 0.0;
    double absolute_error = 0.0;
    double tolerance = 0.0;
    std::string unit;
    std::string status;
};

struct ValidationReport {
    std::string schema_version = kValidationReportSchemaVersion;
    std::string run_id;
    std::string report_id;
    std::string trace_name;
    std::string host_path = "S8";
    std::string validation_scope;
    std::string validation_lane;
    std::string evidence_tier;
    std::string claim_scope_summary;
    TraceProvenance trace_provenance;
    std::string baseline_package_id;
    std::string des_contract_state = "not_requested";
    uint64_t des_required_subsystem_count = 0;
    uint64_t des_satisfied_subsystem_count = 0;
    std::vector<std::string> des_contract_gaps;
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
    double completeness = 0.0;
    std::vector<ValidationCheck> checks;
    std::vector<LayerErrorBudgetEntry> error_budget;
    std::vector<std::string> benchmark_manifests;
    std::vector<std::string> calibration_inputs;
    std::vector<std::string> open_gaps;
};

struct ResourceDesEventBudget {
    size_t max_committed_events = 0;
    size_t max_same_time_commits = 0;
};

ResourceDesEventBudget derive_resource_des_event_budget(const S2ExecutionTrace &trace);

struct S7ResourceSemanticReport {
    ContractResult result;
    ResourceInvariantReport invariant_report;
    std::vector<ResourceOperationRecord> operations;
    std::vector<NetworkDemandRecord> network_demands;
    std::vector<ResourceFeedback> feedback;
    std::vector<TileSim::Runtime::RuntimeTrigger> runtime_triggers;
    std::vector<Fabric::ExecutionRecord> fabric_timeline;
    std::map<std::string, Fabric::ModuleStats> fabric_module_stats;
    std::vector<std::string> fabric_fallback_reasons;
    std::vector<Fabric::HotspotTicket> fabric_hotspots;
    std::vector<CycleRefinementCandidate> cycle_refinement_candidates;
    uint64_t completion_time_ps = 0;
    std::string scheduling_path;
    std::string des_termination;
    std::string des_committed_event_digest;
    uint64_t des_committed_event_count = 0;
    uint64_t des_max_committed_events = 0;
    uint64_t des_max_same_time_commits = 0;
    std::vector<SimulationEventIngressRecord> des_committed_events;
    // Canonical collective plans captured from the S5 state machine. These are
    // copied only from the live coordinator after DES completion; callers must
    // never derive steps from aggregate metrics or topology.
    std::map<std::string, std::vector<TileSim::Collective::CollectiveStep>> collective_plans;
};

struct S7HostResult {
    std::shared_ptr<const DenseRuntimeSnapshot> dense_snapshot;
    std::string dense_state_evidence_json;
    uint64_t dense_prior_committed_events = 0;
    uint64_t dense_processed_new_events = 0;
    SubsystemExecutionResult execution_result;
    std::string host_path = "S7";
    std::vector<std::string> event_log;
    S7ResourceSemanticReport resource_semantic_report;
    S7ExecutionEnvelope execution_envelope;
    ValidationReport validation_report;
    MetricsReport metrics_report;
    TailCauseChainReport tail_cause_chain_report;
    std::vector<TailCauseChainReport> request_attribution_reports;
    bool has_metrics_report = false;
    bool has_tail_cause_chain_report = false;
    bool has_resource_semantic_report = false;
};

class S7GpuCommunicationDemandIngress final : public IGpuCommunicationDemandSink {
  public:
    S7GpuCommunicationDemandIngress();
    explicit S7GpuCommunicationDemandIngress(Fabric::TopologySpec topology,
                                             uint64_t initial_time_ps = 0);

    ContractResult preflight(const GpuCommunicationDemandBatch &batch) const override;
    ContractResult ingest(const GpuCommunicationDemandBatch &batch) override;
    const ContractResult &initialization_result() const noexcept;
    const ContractResult &execution_state() const noexcept;
    const std::vector<CommunicationDemandContract> &accepted_demands() const noexcept;
    const std::vector<Fabric::ExecutionRecord> &fabric_timeline() const noexcept;
    uint64_t logical_time_ps() const noexcept;

  private:
    Fabric::TopologySpec topology_;
    ContractResult initialization_result_;
    ContractResult execution_state_;
    std::map<std::string, std::unique_ptr<Fabric::IFabricModule>> fabric_modules_;
    std::map<std::string, ContractResult> fabric_module_initialization_errors_;
    std::vector<CommunicationDemandContract> accepted_demands_;
    std::vector<Fabric::ExecutionRecord> fabric_timeline_;
    uint64_t logical_time_ps_ = 0;
};

class S7Host {
  public:
    // Explicit data-only owner state; configuration is rebound by the verified Dense host.
    template<class A> void dense_archive(A &a) {
        a(kv_cache_,device_);
        uint64_t count=placed_devices_.size();a(count);
        if(count>100000)throw std::runtime_error("DENSE_ARCHIVE_PLACEMENT_LIMIT");
        if(a.reading) {
            placed_devices_.clear();
            for(uint64_t i=0;i<count;++i){std::string id;a(id);
                if(id.empty() || placed_devices_.count(id))throw std::runtime_error("DENSE_ARCHIVE_PLACEMENT_DUPLICATE");
                auto &owner=device_for(id);a(owner);
            }
        } else for(auto &[id,owner]:placed_devices_){auto key=id;a(key,owner);}
        a(collective_,resource_fragments_,resource_calls_,resource_demand_routes_,resource_demand_ready_times_ps_,completed_resource_demand_ids_,resource_global_time_ps_);
    }

    S7Host();
    S7Host(TileSim::Memory::KVCacheStateMachineConfig kv_config,
           TileSim::S4::DeviceResourceProfile device_profile,
           std::map<std::string, TileSim::S4::DeviceResourceProfile> placement_profiles = {});

    S7HostResult execute(const S7HostRequest &request) const;
    Device::GpuParticipationExecutionResult execute_gpu_participation(
        const GpuParticipationRequest &request,
        const std::shared_ptr<Device::IGpuTaskExecutionAdapter> &execution_adapter,
        const std::shared_ptr<IGpuCommunicationDemandSink> &communication_sink,
        const std::shared_ptr<IGpuObservationEvidenceSink> &observation_sink,
        const GpuNetworkObservation *observation = nullptr) const;
    ResourceSemanticStepResult
    submit_resource_intent(const FragmentResourceIntent &intent) noexcept;
    ResourceSemanticStepResult
    complete_resource_network_demand(const std::string &demand_id,
                                     uint64_t completion_time_ps) noexcept;
    ResourceInvariantReport check_resource_invariants() const noexcept;
    std::string resource_boundary_state_json() const;
    void validate_device_snapshot(const std::vector<ResourceOperationRecord>&,
                                  const std::map<std::string,S4::DeviceResourceTask>&) const;
    std::string save_resource_kv_state() const;
    void load_resource_kv_state(const std::string &);
    ContractResult commit_resource_kv_write(const std::string &,const std::string &,const std::string &,uint64_t,uint64_t);
    ContractResult validate_resource_kv_read(const std::string &,const std::string &,const std::string &,uint64_t,uint64_t,bool exact_prefix=false) const;
    ContractResult extend_resource_call(const std::string &call_id, uint64_t additional_fragments) noexcept;

    static std::optional<TileSim::Runtime::RuntimeTrigger>
    runtime_trigger_from_resource_feedback(const ResourceFeedback &feedback);

  private:
    void retire_completed_resource_call(const std::string &call_id, uint64_t completion_time_ps);

    enum class ResourceDemandOwner { KvCache, Collective };

    struct ResourceFragmentProgress {
        std::string request_id;
        std::string model_execution_call_id;
        std::string batch_id;
        std::string iteration_id;
        uint64_t completion_time_ps = 0;
        std::vector<std::string> dependency_fragment_ids;
        std::optional<TileSim::S4::DeviceResourceTask> deferred_device_task;
        std::optional<TileSim::Collective::CollectiveOperation> deferred_collective_operation;
        bool kv_pending = false;
        bool collective_pending = false;
    };

    struct ResourceCallProgress {
        uint64_t expected_fragment_count = 0;
        std::set<std::string> fragment_ids;
        bool completion_emitted = false;
    };

    TileSim::Memory::KVCacheStateMachineConfig kv_config_;
    TileSim::S4::DeviceResourceProfile device_profile_;
    std::map<std::string, TileSim::S4::DeviceResourceProfile> placement_profiles_;
    TileSim::Memory::KVCacheStateMachine kv_cache_;
    TileSim::S4::DeviceResourceStateMachine device_;
    std::map<std::string, TileSim::S4::DeviceResourceStateMachine> placed_devices_;
    TileSim::S4::DeviceResourceStateMachine &device_for(const std::string &placement);
    TileSim::Collective::CollectiveStateMachine collective_;
    std::map<std::string, ResourceFragmentProgress> resource_fragments_;
    std::map<std::string, ResourceCallProgress> resource_calls_;
    std::map<std::string, std::pair<ResourceDemandOwner, std::string>> resource_demand_routes_;
    std::map<std::string, uint64_t> resource_demand_ready_times_ps_;
    std::set<std::string> completed_resource_demand_ids_;
    uint64_t resource_global_time_ps_ = 0;

    S7HostResult execute_dense_runtime(const S7HostRequest&, const S1RuntimeTrace&) const;
    S7ResourceSemanticReport execute_s2_resource_semantics(
        const SubsystemExecutionRequest &request,
        const std::map<std::string, uint64_t> &node_release_times_ps,
        const std::map<std::string, std::vector<std::string>> &completed_request_ids_by_node,
        bool collect_detailed_evidence = true) const;
    ResourceSemanticStepResult
    apply_kv_cache_control(const TileSim::Memory::KVCacheOperation &operation) noexcept;
    void append_resource_call_completion_if_ready(const std::string &call_id,
                                                  std::vector<ResourceFeedback> &feedback);
};

class ChakraImporter {
  public:
    S2ExecutionTrace import_json(const std::string &path) const;
};

} // namespace Core
} // namespace TileSim

#endif // TILESIM_CORE_LAYER_ADAPTERS_H
