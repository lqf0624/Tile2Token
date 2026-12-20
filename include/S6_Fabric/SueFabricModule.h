#pragma once
#include "S6_Fabric/ModularFabric.h"
#include "S6_Fabric/FlowDesFabricModule.h"
namespace TileSim::Fabric {
// Native SUE closed-window execution. No Analytical substitution on failure.
class SueFabricModule final : public IFabricModule {
  public:
    std::string module_id() const override {
        return "sue_scale_up_des";
    }
    FabricDomainKind module_kind() const override {
        return FabricDomainKind::ScaleUp;
    }
    FidelityLevel fidelity_level() const override {
        return FidelityLevel::DES;
    }
    void load_domain_spec(const DomainSpec &, const ModuleBindingSpec &,
                          const TopologySpec &) override;
    bool validate_domain_spec(std::string &) const override;
    FabricCapabilities capabilities() const override;
    std::string preflight_transfer(const TransferRequest &) const override;
    TransferPlan plan_transfer(const TransferRequest &) override;
    TransferResult execute_transfer(const TransferRequest &, const ExecutionContext &) override;
    void reserve_resources(const Reservation &) override {}
    void release_resources(const Reservation &) override {}
    ModuleStats collect_stats() const override {
        return stats_;
    }
    std::string export_debug_state() const override;
    // Module-local causal history checkpoint. Dense joint restore remains unsupported.
    std::string export_causal_history() const;
    void restore_causal_history(const std::string &);
    void validate_execution_complete() const override;
    bool async_enabled() const override { return online_mode_; }
    FlowDesFabricModule::AsyncUpdate submit_async(const TransferRequest &, SimTime) override;
    FlowDesFabricModule::AsyncUpdate advance_async(uint64_t epoch, SimTime) override;
    std::string online_evidence_json() const;


  private:
    struct OnlineState;
    std::shared_ptr<OnlineState> online_;
    bool online_mode_ = false;
    std::map<std::string, uint64_t> qos_vcs_, native_llr_;
    FlowDesFabricModule::AsyncUpdate online_update(SimTime);
    void start_online(SimTime);
    void validate_online_complete() const;
    struct DeclaredFlow {
        std::string phase, source, destination, role;
        SimTime release = 0;
        size_t bytes = 0;
        bool consumed = false;
    };
    struct CausalFlow {
        std::string phase, source, destination;
        size_t bytes = 0;
        SimTime requested = 0, release = 0;
    };
    std::vector<CausalFlow> causal_flows_;
    std::string causal_result_, causal_states_, last_job_directory_;
    SimTime causal_origin_ = 0;
    bool causal_mode_ = false;
    TransferResult execute_causal_transfer(const TransferRequest &, const ExecutionContext &);
    std::string causal_config_sha() const;
    std::vector<DeclaredFlow> declared_;
    std::string joint_json_, cached_json_;
    SimTime origin_ = 0;
    bool native_attempted_ = false;
    DomainSpec domain_;
    ModuleBindingSpec binding_;
    TopologySpec topology_;
    ModuleStats stats_;
    SimTime last_finish_ = 0;
    std::vector<std::string> endpoints_;
    std::string parameter(const std::string &) const;
};
} // namespace TileSim::Fabric
