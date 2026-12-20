#ifndef TILESIM_S6_FABRIC_MODULAR_FABRIC_H
#define TILESIM_S6_FABRIC_MODULAR_FABRIC_H

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace TileSim {
namespace Fabric {

using SimTime = uint64_t; // picoseconds

enum class FabricDomainKind {
    ScaleUp,
    ScaleOut
};

enum class FidelityLevel {
    Analytical,
    DES,
    Cycle
};

struct DeviceSpec {
    std::string device_id;
    std::string device_type;
    std::string group_id;
    std::string gpu_model;
};

struct LinkSpec {
    std::string src_device;
    std::string dst_device;
    std::string domain_id;
    double bandwidth_gbps = 0.0;
    double latency_us = 0.0;
    std::string link_id;
};

struct ModuleBindingSpec {
    std::string module_name;
    std::string module_version;
    FabricDomainKind module_kind = FabricDomainKind::ScaleUp;
    std::string config_profile;
    std::map<std::string, std::string> override_params;
};

struct DomainSpec {
    std::string domain_id;
    FabricDomainKind domain_type = FabricDomainKind::ScaleUp;
    std::vector<std::string> member_devices;
    std::string module_binding;
    FidelityLevel default_fidelity = FidelityLevel::Analytical;
    std::string failure_policy;
    // Optional concrete protocol identity; absent preserves legacy domain semantics.
    std::string network_type;
};

struct TopologySpec {
    std::string topology_name;
    std::string topology_id;
    std::vector<DeviceSpec> devices;
    std::vector<LinkSpec> links;
    std::vector<DomainSpec> domains;
    std::vector<ModuleBindingSpec> module_bindings;
    std::map<std::string, std::string> routing_policies;
    std::map<std::string, std::string> transport_policies;
    std::map<std::string, std::string> calibration_profiles;
};

struct RequestSpec {
    std::string request_id;
    std::string batch_id;
    std::string phase;
    std::string collective_type;
    size_t message_size_bytes = 0;
    int tp_degree = 1;
    std::vector<std::string> participants;
    SimTime release_time_ps = 0;
    SimTime memory_latency_ps = 0;
    SimTime device_latency_ps = 0;
    std::map<std::string, std::string> resource_annotations;
};

struct ScenarioSpec {
    std::string scenario_name;
    TopologySpec topology;
    std::vector<RequestSpec> requests;
};

struct FabricCapabilities {
    std::vector<std::string> supported_topologies;
    std::vector<std::string> supported_transport_modes;
    std::vector<std::string> supported_failure_modes;
};

enum class EndpointPath { Unspecified, CopyEngine, Sm };

struct TransferRequest {
    std::string request_id;
    std::string collective_id;
    std::string phase_id;
    std::string collective_type;
    std::string collective_role;
    std::vector<std::string> src_endpoints;
    std::vector<std::string> dst_endpoints;
    size_t message_bytes = 0;
    std::string transport_hint;
    std::string path_hint;
    std::string dependency_tag;
    std::string qos_class;
    std::string algorithm_hint;
    bool concurrent_streams = false;
    size_t concurrent_flow_count = 1;
    std::map<std::string, std::string> participant_groups;
    size_t participant_count = 0;
    size_t collective_rounds = 1;
    // In endpoint DES, the resource owner is independent of the wire source (e.g. a peer read).
    EndpointPath endpoint_path = EndpointPath::Unspecified;
    std::string endpoint_issuer;
    std::string endpoint_protocol;
    SimTime isolated_service_ps = 0; // optional service cap, excluding propagation
};

struct TransferPlan {
    std::string plan_id;
    std::string domain_id;
    std::string module_binding;
    SimTime estimated_duration_ps = 0;
};

struct Reservation {
    std::string phase_id;
    SimTime start_time_ps = 0;
    SimTime finish_time_ps = 0;
};

struct ExecutionContext {
    SimTime logical_time_ps = 0;
    std::string request_id;
};

enum class FabricEventKind {
    RouteSelected,
    Enqueue,
    CreditWait,
    Dequeue,
    ServiceStart,
    ServiceComplete,
    PacketLoss,
    Retransmission,
    CreditReturn,
    TransferComplete,
    CapacityPressureStart,
    CapacityPressureEnd
};

struct FabricExecutionEvent {
    FabricEventKind kind = FabricEventKind::RouteSelected;
    std::string phase_id;
    std::string link_id;
    std::string port_id;
    SimTime time_ps = 0;
    size_t attempt = 0;
};

struct TransferResult {
    std::map<std::string, std::string> backend_annotations;
    SimTime start_time_ps = 0;
    SimTime finish_time_ps = 0;
    SimTime queue_delay_ps = 0;
    SimTime serialization_delay_ps = 0;
    SimTime congestion_delay_ps = 0;
    SimTime service_busy_time_ps = 0;
    SimTime profile_queueing_delay_ps = 0;
    SimTime propagation_delay_ps = 0;
    SimTime service_delay_ps = 0;
    SimTime completion_delay_ps = 0;
    SimTime backpressure_delay_ps = 0;
    std::string profile_id;
    std::string profile_selection;
    std::string profile_asset_id;
    std::string profile_asset_sha256;
    std::string profile_source_id;
    std::string profile_generation_path;
    std::string profile_source_mode;
    std::string profile_calibration_level;
    std::string profile_claim_scope;
    bool elapsed_time_includes_queue_delay = false;
    bool has_service_busy_time = false;
    std::map<std::string, double> resource_usage;
    std::string fallback_reason;
    std::vector<std::string> actual_path;
    std::vector<FabricExecutionEvent> execution_events;
    size_t retransmission_count = 0;
    size_t flow_control_stall_count = 0;
    // Directed physical links retained independently from per-hop execution events.
    std::map<std::string, std::pair<std::string, std::string>> link_endpoints;
};

bool is_fatal_transfer_failure(const std::string &reason) noexcept;

struct ModuleStats {
    std::string module_id;
    std::string module_kind;
    std::string fidelity_level;
    // Byte counters are part of the lossless execution-replay contract. Keep
    // them as uint64_t through aggregation and JSON emission; converting to
    // double would lose integer precision above 2^53.
    std::uint64_t total_bytes = 0;
    double total_queue_delay_us = 0.0;
    double total_congestion_delay_us = 0.0;
    double total_runtime_us = 0.0;
    size_t transfers_executed = 0;
    double total_algorithm_rounds = 0.0;
    std::vector<std::string> hotspots;
};

struct CollectivePhase {
    std::string phase_id;
    std::string domain_id;
    std::string module_binding;
    FidelityLevel required_fidelity = FidelityLevel::Analytical;
    std::string collective_type;
    std::string collective_algorithm;
    size_t collective_rounds = 1;
    std::string transport_hint;
    std::string cross_domain_role;
    size_t message_bytes = 0;
    std::vector<std::string> participants;
    std::map<std::string, std::string> participant_groups;
    std::string dependency_phase_id;
    std::vector<std::string> dependency_phase_ids;
};

struct CollectivePlan {
    std::string collective_id;
    std::vector<CollectivePhase> phases;
};

struct HotspotTicket {
    std::string hotspot_type;
    std::string resource_scope;
    std::string phase_id;
    SimTime time_window_ps = 0;
    std::string required_observation;
};

struct ExecutionRecord {
    std::string request_id;
    std::string collective_id;
    std::string phase_id;
    std::string collective_algorithm;
    size_t collective_rounds = 1;
    size_t participant_count = 0;
    std::string module_id;
    std::string domain_id;
    std::string module_kind;
    std::string fidelity_level;
    SimTime release_time_ps = 0;
    SimTime memory_latency_ps = 0;
    SimTime device_latency_ps = 0;
    SimTime start_time_ps = 0;
    SimTime finish_time_ps = 0;
    SimTime queue_delay_ps = 0;
    SimTime serialization_delay_ps = 0;
    SimTime congestion_delay_ps = 0;
    SimTime service_busy_time_ps = 0;
    SimTime profile_queueing_delay_ps = 0;
    SimTime propagation_delay_ps = 0;
    SimTime service_delay_ps = 0;
    SimTime completion_delay_ps = 0;
    SimTime backpressure_delay_ps = 0;
    std::string profile_id;
    std::string profile_selection;
    std::string profile_asset_id;
    std::string profile_asset_sha256;
    std::string profile_source_id;
    std::string profile_generation_path;
    std::string profile_source_mode;
    std::string profile_calibration_level;
    std::string profile_claim_scope;
    bool elapsed_time_includes_queue_delay = false;
    bool has_service_busy_time = false;
    std::map<std::string, std::string> resource_annotations;
    std::vector<std::string> actual_path;
    std::vector<FabricExecutionEvent> execution_events;
    size_t retransmission_count = 0;
    size_t flow_control_stall_count = 0;
    // Directed physical links retained independently from per-hop execution events.
    std::map<std::string, std::pair<std::string, std::string>> link_endpoints;
};

struct SimulationReport {
    std::string scenario_name;
    double end_to_end_latency_us = 0.0;
    std::vector<ExecutionRecord> timeline;
    std::map<std::string, ModuleStats> module_stats;
    std::vector<std::string> fallback_reasons;
    std::vector<HotspotTicket> hotspots;

    std::string to_json() const;
};

// Backend-neutral DES progress: absolute ps frontier and stale-wakeup generation.
struct FabricAsyncProgress {
    std::vector<std::string> completed;
    std::optional<SimTime> wake_ps;
    uint64_t epoch = 0;
    bool stale = false;
};
struct FabricAsyncUpdate {
    FabricAsyncProgress progress;
    std::vector<std::pair<std::string, TransferResult>> completed;
    std::vector<std::pair<std::string, bool>> pressure_changes;
};

class IFabricModule {
public:
    virtual ~IFabricModule() = default;

    virtual std::string module_id() const = 0;
    virtual FabricDomainKind module_kind() const = 0;
    virtual FidelityLevel fidelity_level() const = 0;

    virtual void load_domain_spec(const DomainSpec& domain_spec,
                                  const ModuleBindingSpec& binding_spec,
                                  const TopologySpec& topology_spec) = 0;
    virtual bool validate_domain_spec(std::string& reason) const = 0;
    virtual FabricCapabilities capabilities() const = 0;

    virtual std::string preflight_transfer(const TransferRequest &request) const {
        static_cast<void>(request);
        return {};
    }
    virtual TransferPlan plan_transfer(const TransferRequest& request) = 0;
    virtual TransferResult execute_transfer(const TransferRequest& request,
                                            const ExecutionContext& context) = 0;
    virtual void reserve_resources(const Reservation& reservation) = 0;
    virtual void release_resources(const Reservation& reservation) = 0;

    virtual bool async_enabled() const { return false; }
    virtual FabricAsyncUpdate submit_async(const TransferRequest &, SimTime) {
        throw std::runtime_error("FABRIC_ASYNC_UNSUPPORTED");
    }
    virtual FabricAsyncUpdate advance_async(uint64_t, SimTime) {
        throw std::runtime_error("FABRIC_ASYNC_UNSUPPORTED");
    }
    virtual std::string async_evidence_json() const { return "{}"; }

    // Reject incomplete predeclared execution contracts before publishing metrics.
    virtual void validate_execution_complete() const {}
    virtual ModuleStats collect_stats() const = 0;
    virtual std::string export_debug_state() const = 0;
};

class FabricRegistry {
public:
    using ModuleFactory = std::function<std::unique_ptr<IFabricModule>()>;

    static FabricRegistry& instance();

    void register_factory(const std::string& module_name, ModuleFactory factory);
    bool has_factory(const std::string& module_name) const;
    std::unique_ptr<IFabricModule> create(const std::string& module_name) const;

private:
    std::map<std::string, ModuleFactory> factories_;
};

class GenericFabricModule : public IFabricModule {
public:
    GenericFabricModule(const std::string& module_id,
                        FabricDomainKind kind,
                        FidelityLevel fidelity);

    std::string module_id() const override;
    FabricDomainKind module_kind() const override;
    FidelityLevel fidelity_level() const override;

    void load_domain_spec(const DomainSpec& domain_spec,
                          const ModuleBindingSpec& binding_spec,
                          const TopologySpec& topology_spec) override;
    bool validate_domain_spec(std::string& reason) const override;
    FabricCapabilities capabilities() const override;

    std::string preflight_transfer(const TransferRequest &request) const override;
    TransferPlan plan_transfer(const TransferRequest& request) override;
    TransferResult execute_transfer(const TransferRequest& request,
                                    const ExecutionContext& context) override;
    void reserve_resources(const Reservation& reservation) override;
    void release_resources(const Reservation& reservation) override;

    ModuleStats collect_stats() const override;
    std::string export_debug_state() const override;

private:
    std::vector<LinkSpec> find_path(const std::string &source,
                                    const std::string &destination) const;
    bool link_belongs_to_domain(const LinkSpec &link) const;
    std::vector<std::pair<std::string, std::string>>
    endpoint_pairs(const TransferRequest &request) const;

    std::string module_id_;
    FabricDomainKind kind_;
    FidelityLevel fidelity_;
    DomainSpec domain_spec_;
    ModuleBindingSpec binding_spec_;
    TopologySpec topology_spec_;
    ModuleStats stats_;
    SimTime next_available_time_ps_ = 0;
    // Legacy domain reservations are a global floor. Routed DES additionally
    // reserves only the serialization intervals of the declared resources.
    using Resource = std::pair<std::string, std::string>;
    using Intervals = std::map<SimTime, SimTime>;
    std::map<Resource, Intervals> reservations_;
    std::string contention_scope_ = "domain";
    std::string disabled_link_, offline_endpoint_;
    bool reserve_path(const TransferRequest &, const ExecutionContext &, TransferResult &);
    double bandwidth_gbps_ = 0.0;
    double latency_us_ = 0.0;
    double queue_factor_ = 0.0;
    double congestion_factor_ = 0.0;
    double oversubscription_factor_ = 1.0;
    double algorithm_latency_weight_ = 0.0;
    bool has_calibration_profile_ = false;
    bool profile_timing_invalid_ = false;
    bool profile_binding_value_invalid_ = false;
    std::string profile_id_;
    std::string profile_selection_;
    std::string profile_asset_id_;
    std::string profile_asset_sha256_;
    std::string profile_source_id_;
    std::string profile_generation_path_;
    std::string profile_source_mode_;
    std::string profile_calibration_level_;
    std::string profile_claim_scope_;
    std::string profile_domain_kind_;
    std::string profile_domain_id_;
    std::string profile_gpu_model_;
    std::string profile_node_topology_;
    std::string profile_topology_id_;
    std::string profile_link_id_;
    SimTime profile_message_min_bytes_ = 0;
    SimTime profile_message_max_bytes_ = 0;
    std::string profile_collective_type_;
    std::string profile_algorithm_;
    bool profile_concurrent_streams_ = false;
    size_t profile_concurrent_flow_count_ = 1;
    size_t profile_collective_rounds_ = 1;
    bool profile_kv_handoff_ = false;
    SimTime profile_reference_bytes_ = 0;
    SimTime profile_serialization_ps_ = 0;
    SimTime profile_queueing_ps_ = 0;
    SimTime profile_propagation_ps_ = 0;
    SimTime profile_service_ps_ = 0;
    SimTime profile_completion_ps_ = 0;
    SimTime profile_backpressure_ps_ = 0;
    double profile_effective_bandwidth_gbps_ = 0.0;
};

class HierarchicalCollectivePlanner {
public:
    CollectivePlan plan_request(const RequestSpec& request,
                                const TopologySpec& topology) const;
};

class FidelityController {
public:
    std::string select_module(const DomainSpec& domain,
                              const std::string& configured_module) const;
    HotspotTicket escalate_module(const CollectivePhase& phase,
                                  const TransferResult& result) const;
    std::string fallback_module(const CollectivePhase& phase,
                                const std::string& reason) const;
};

class AstraStyleEventExecutor {
public:
    SimulationReport run(const ScenarioSpec& scenario);
};

class ScenarioLoader {
public:
    ScenarioSpec load_from_file(const std::string& path) const;
    ScenarioSpec load_from_string(const std::string& content) const;
};

class CalibrationLoader {
public:
    std::map<std::string, std::string> load_profile_from_file(const std::string& path) const;
};

void register_builtin_fabric_modules();

std::string to_string(FabricDomainKind kind);
std::string to_string(FidelityLevel level);
std::string to_string(FabricEventKind kind);
FabricDomainKind fabric_domain_kind_from_string(const std::string& value);
FidelityLevel fidelity_level_from_string(const std::string& value);

} // namespace Fabric
} // namespace TileSim

#endif // TILESIM_S6_FABRIC_MODULAR_FABRIC_H
