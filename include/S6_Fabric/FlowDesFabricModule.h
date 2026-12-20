#ifndef TILESIM_S6_FABRIC_FLOW_DES_FABRIC_MODULE_H
#define TILESIM_S6_FABRIC_FLOW_DES_FABRIC_MODULE_H

#include "S6_Fabric/ModularFabric.h"
#include "Core/AdaptiveSharedLink.h"

#include <map>
#include <set>
#include <stdexcept>

namespace TileSim {
namespace Fabric {

class FlowDesFabricModule final : public IFabricModule {
  public:
    // Explicit data-only owner state; configuration is rebound by the verified Dense host.
    template<class A> void dense_archive(A &a) {
        a(port_available_ps_,stats_,transfer_sequence_);
        std::string tag="random_stream/xorshift64-v1";a(tag);
        if(tag!="random_stream/xorshift64-v1")throw std::runtime_error("DENSE_SNAPSHOT_RANDOM_STREAM_MISSING");
        a(random_state_);
        if(random_loss_ppm_ && !random_state_)throw std::runtime_error("DENSE_SNAPSHOT_RANDOM_STREAM_INVALID");
    }

    FlowDesFabricModule(std::string module_id, FabricDomainKind kind);

    std::string module_id() const override;
    FabricDomainKind module_kind() const override;
    FidelityLevel fidelity_level() const override;
    void load_domain_spec(const DomainSpec &, const ModuleBindingSpec &,
                          const TopologySpec &) override;
    bool validate_domain_spec(std::string &reason) const override;
    FabricCapabilities capabilities() const override;
    std::string preflight_transfer(const TransferRequest &) const override;
    TransferPlan plan_transfer(const TransferRequest &) override;
    TransferResult execute_transfer(const TransferRequest &, const ExecutionContext &) override;
    void reserve_resources(const Reservation &) override;
    void release_resources(const Reservation &) override;
    ModuleStats collect_stats() const override;
    std::string export_debug_state() const override;

    using AsyncUpdate = FabricAsyncUpdate;
    bool async_enabled() const override { return endpoint_enabled_ || static_cast<bool>(shared_service_); }
    // Resolve an untyped Dense communication demand using the selected domain policy.
    void bind_endpoint(TransferRequest &) const;
    AsyncUpdate submit_async(const TransferRequest &, SimTime now) override;
    AsyncUpdate advance_async(uint64_t epoch, SimTime now) override;
    AsyncUpdate change_capacity_async(uint64_t rate, SimTime now);
    // Explicit exogenous interventions, offsets from first network submission.
    const std::vector<std::pair<SimTime,uint64_t>> &capacity_changes() const { return capacity_changes_; }
    const std::vector<std::pair<SimTime,uint64_t>> &background_arrivals() const { return background_arrivals_; }
    AsyncUpdate submit_background_async(const std::string &id, uint64_t bytes, SimTime now);
    std::string async_evidence_json() const override;
    // Exact in-process state copy for the reservation-based Flow DES backend.
    // Async shared service and credit/flit backends require their own importers.
    std::unique_ptr<FlowDesFabricModule> clone_boundary_state() const;
    std::string reservation_boundary_state_json() const;
  private:
    AsyncUpdate finish_async(Core::SharedLinkProgress, SimTime now);
    struct EndpointFractions { double sm; double copy; };
    struct EndpointTransfer {
        std::string link;
        std::string issuer;
        EndpointPath path;
        EndpointFractions profile;
        long double remaining_bytes;
        long double capacity_bytes_per_ps;
        long double cap_bytes_per_ps;
        long double rate_bytes_per_ps = 0;
    };
    struct EndpointRule {
        EndpointPath path;
        bool read;
        std::string protocol;
        double service_gbps;
    };
    std::map<std::string, EndpointRule> endpoint_rules_;
    void configure_endpoint_service();
    AsyncUpdate submit_endpoint(const TransferRequest &, SimTime now);
    Core::SharedLinkProgress advance_endpoint_clock(SimTime now);
    void schedule_endpoint_wake(Core::SharedLinkProgress &);
    bool endpoint_enabled_ = false;
    std::map<std::string, EndpointFractions> endpoint_profiles_;
    std::map<std::string, EndpointTransfer> endpoint_transfers_;
    std::set<std::string> endpoint_submitted_;
    SimTime endpoint_time_ps_ = 0;
    std::optional<SimTime> endpoint_wake_ps_;
    uint64_t endpoint_epoch_ = 0;
    struct AsyncTransfer { TransferRequest request; SimTime start, latency, solo; std::string link; bool background; std::vector<FabricExecutionEvent> pressure_events; };
    std::unique_ptr<Core::SharedLinkService> shared_service_;
    std::map<std::string, AsyncTransfer> async_transfers_;
    std::set<std::string> pressured_;
    std::vector<std::pair<SimTime,uint64_t>> capacity_changes_, background_arrivals_;
    std::vector<Core::SharedLinkBoundary> async_boundaries_;
    uint64_t initial_shared_capacity_ = 0, async_completed_ = 0, async_bytes_ = 0;
    std::string service_mode_;
    struct DirectedLink {
        std::string id;
        std::string calibration_link_id;
        std::string source;
        std::string destination;
        double bandwidth_gbps = 0.0;
        SimTime latency_ps = 0;
    };

    std::vector<DirectedLink> path(const std::string &source, const std::string &destination) const;

    std::string module_id_;
    FabricDomainKind kind_;
    DomainSpec domain_;
    ModuleBindingSpec binding_;
    std::vector<DirectedLink> links_;
    std::map<std::string, SimTime> port_available_ps_;
    ModuleStats stats_;
    double default_bandwidth_gbps_ = 0.0;
    SimTime default_latency_ps_ = 0;
    size_t loss_every_n_transfers_ = 0;
    size_t max_retransmissions_ = 1;
    size_t transfer_sequence_ = 0;
    uint64_t random_loss_ppm_ = 0, random_state_ = 1;
    std::string configuration_error_;
    std::unique_ptr<GenericFabricModule> profile_decoder_;
};

using ExternalFabricExecutor =
    std::function<TransferResult(const TransferRequest &, const ExecutionContext &)>;

class ExternalFabricAdapter final : public IFabricModule {
  public:
    ExternalFabricAdapter(std::string module_id, FabricDomainKind kind,
                          ExternalFabricExecutor executor);

    std::string module_id() const override;
    FabricDomainKind module_kind() const override;
    FidelityLevel fidelity_level() const override;
    void load_domain_spec(const DomainSpec &, const ModuleBindingSpec &,
                          const TopologySpec &) override;
    bool validate_domain_spec(std::string &reason) const override;
    FabricCapabilities capabilities() const override;
    TransferPlan plan_transfer(const TransferRequest &) override;
    TransferResult execute_transfer(const TransferRequest &, const ExecutionContext &) override;
    void reserve_resources(const Reservation &) override;
    void release_resources(const Reservation &) override;
    ModuleStats collect_stats() const override;
    std::string export_debug_state() const override;

  private:
    std::string module_id_;
    FabricDomainKind kind_;
    ExternalFabricExecutor executor_;
    DomainSpec domain_;
    ModuleBindingSpec binding_;
    ModuleStats stats_;
};

} // namespace Fabric
} // namespace TileSim

#endif
