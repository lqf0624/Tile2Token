#ifndef TILESIM_S6_FABRIC_NATIVE_ONLINE_FABRIC_MODULE_H
#define TILESIM_S6_FABRIC_NATIVE_ONLINE_FABRIC_MODULE_H

#include "S6_Fabric/ModularFabric.h"
#include <set>
#include <optional>

namespace TileSim::Fabric {
// A persistent external DES, driven conservatively by the host's global clock.
// Native state stays in one child process; boundary restore is unsupported.
class NativeOnlineFabricModule final : public IFabricModule {
  public:
    enum class Backend { SueSim, SoftUe, UeSim };
    explicit NativeOnlineFabricModule(const std::string &network_type = "sue");
    explicit NativeOnlineFabricModule(Backend backend);
    ~NativeOnlineFabricModule() override;
    std::string module_id() const override;
    FabricDomainKind module_kind() const override;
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
    bool async_enabled() const override {
        return true;
    }
    FabricAsyncUpdate submit_async(const TransferRequest &, SimTime) override;
    FabricAsyncUpdate advance_async(uint64_t, SimTime) override;
    // Called at a closed host timestamp, before any later external input.
    // The saved native reply becomes visible only through its scheduled wake.
    bool causal_batch() const;
    struct Window {
        uint64_t epoch, wake_ps, silent_ticks;
    };
    std::optional<Window> close_timestamp(SimTime now, SimTime bound);
    std::string async_evidence_json() const override;
    void validate_execution_complete() const override;
    ModuleStats collect_stats() const override {
        return stats_;
    }
    std::string export_debug_state() const override {
        return async_evidence_json();
    }

  private:
    struct Session;
    struct Pending {
        TransferRequest request;
        SimTime release;
        bool pressured = false;
        std::vector<FabricExecutionEvent> pressure_events;
    };
    std::string parameter(const std::string &) const;
    void start(SimTime);
    FabricAsyncUpdate consume(const std::string &, SimTime);
    DomainSpec domain_;
    ModuleBindingSpec binding_;
    TopologySpec topology_;
    std::vector<std::string> endpoints_;
    std::string hub_;
    Backend backend_;
    std::unique_ptr<Session> session_;
    std::map<uint64_t, Pending> pending_;
    std::set<std::string> submitted_;
    std::map<std::string, std::pair<std::string, std::string>> links_;
    ModuleStats stats_;
    uint64_t origin_ = 0, epoch_ = 0, sequence_ = 0, total_bytes_ = 0;
    std::string last_response_;
    std::vector<std::string> queued_submissions_;
    std::string deferred_response_;
    SimTime batch_time_ = 0;
};
} // namespace TileSim::Fabric
#endif
