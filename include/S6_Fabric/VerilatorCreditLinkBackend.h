#ifndef TILESIM_S6_FABRIC_VERILATOR_CREDIT_LINK_BACKEND_H
#define TILESIM_S6_FABRIC_VERILATOR_CREDIT_LINK_BACKEND_H

#include "Core/CycleRefinementContracts.h"
#include "Core/ExternalBackendContracts.h"
#include "S6_Fabric/CreditLinkCycleModel.h"
#include "S6_Fabric/ModularFabric.h"

#include <optional>
#include <string>
#include <vector>

namespace TileSim {
namespace Fabric {

void register_live_credit_link_module();

struct VerilatorCreditLinkRun {
    Core::CycleWindowResult window_result;
    Core::ExternalBackendResult backend_result;
    CreditLinkSnapshot measurement_boundary;
    std::vector<CreditLinkSnapshot> cycle_snapshots;
};

class VerilatorCreditLinkBackend {
  public:
    static Core::ExternalBackendDescriptor descriptor();
    static Core::CycleToolchainIdentity toolchain_identity();

    VerilatorCreditLinkRun run(const Core::CycleWindowRequest &request,
                               const std::vector<CreditLinkInput> &messages,
                               const std::string &waveform_path = {}) const;
    Core::CycleWindowResult
    run_initial_state_sensitivity(const Core::CycleWindowRequest &request,
                                  const std::vector<CreditLinkInput> &messages) const;
};

class VerilatorCreditLinkFabricModule : public IFabricModule {
  public:
    struct RefinementInput {
        Core::CycleWindowRequest window;
        std::vector<CreditLinkInput> messages;
    };

    void set_refinement_input(RefinementInput input);
    std::string module_id() const override;
    FabricDomainKind module_kind() const override;
    FidelityLevel fidelity_level() const override;
    void load_domain_spec(const DomainSpec &domain_spec, const ModuleBindingSpec &binding_spec,
                          const TopologySpec &topology_spec) override;
    bool validate_domain_spec(std::string &reason) const override;
    FabricCapabilities capabilities() const override;
    TransferPlan plan_transfer(const TransferRequest &request) override;
    TransferResult execute_transfer(const TransferRequest &request,
                                    const ExecutionContext &context) override;
    void reserve_resources(const Reservation &reservation) override;
    void release_resources(const Reservation &reservation) override;
    ModuleStats collect_stats() const override;
    std::string export_debug_state() const override;

  private:
    DomainSpec domain_spec_;
    ModuleBindingSpec binding_spec_;
    TopologySpec topology_spec_;
    ModuleStats stats_;
    SimTime next_available_time_ps_ = 0;
    std::optional<RefinementInput> refinement_input_;
};

} // namespace Fabric
} // namespace TileSim

#endif // TILESIM_S6_FABRIC_VERILATOR_CREDIT_LINK_BACKEND_H
