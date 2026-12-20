#ifndef TILESIM_S4_DEVICE_DEVICE_RESOURCE_STATE_MACHINE_H
#define TILESIM_S4_DEVICE_DEVICE_RESOURCE_STATE_MACHINE_H

#include "Core/KernelEfficiency.h"
#include "Core/ResourceSemanticOperationContracts.h"
#include "Core/ResourceSemanticTypes.h"

#include <cstddef>
#include <stdexcept>
#include <cstdint>
#include <map>
#include <string>
#include <vector>
#include <unordered_set>

namespace TileSim {
namespace S4 {

inline constexpr const char *kDeviceResourceProfileSchemaVersion =
    "tilesim.device-resource.profile.v1";

struct DeviceResourceProfile {
    std::string schema_version = kDeviceResourceProfileSchemaVersion;
    std::string profile_id = "analytical_default";
    double peak_tflops = 100.0;
    double memory_bandwidth_gbps = 2000.0;
    double copy_bandwidth_gbps = 1000.0;
    uint64_t launch_overhead_ps = 2'000'000;
    uint32_t compute_engines = 1;
    uint32_t memory_engines = 1;
    uint32_t copy_engines = 1;
    double overlap_efficiency = 0.75;
    // Selected local calibration is an explicit multiplicative residual on
    // the portable analytical service estimate.  It is never a hidden global
    // constant and is carried into the operation attributes below.
    double service_scale = 1.0;
    std::string profile_selection = "portable";
    // Exported claim scope is kept separate from raw provenance because a
    // RealTrace declaration is not a CA-1 workflow decision.
    std::string profile_claim_scope = "exploratory";
    std::string calibration_basis;
    std::string calibration_asset_id;
    std::string calibration_asset_sha256;
    std::string profile_source_id;
    std::string profile_generation_path;
    Core::TraceProvenance provenance;
    Core::KernelEfficiencyConfig kernel_efficiency;
    Core::KernelHardwareLimits kernel_hardware;
};

struct DeviceTaskExecution {
    std::string task_id;
    std::string resource_lane;
    uint64_t ready_time_ps = 0;
    uint64_t start_time_ps = 0;
    uint64_t finish_time_ps = 0;
    uint64_t contention_delay_ps = 0;
    uint64_t compute_service_ps = 0;
    uint64_t memory_service_ps = 0;
    uint64_t copy_service_ps = 0;
};

struct DeviceResourceStepResult {
    TileSim::Core::ContractResult result;
    TileSim::Core::ResourceOperationRecord operation;
    TileSim::Core::ResourceFeedback completion_feedback;
    DeviceTaskExecution execution;

    bool succeeded() const noexcept {
        return result.succeeded();
    }
};

class DeviceResourceStateMachine {
  public:
    // Explicit data-only owner state; configuration is rebound by the verified Dense host.
    template<class A> void dense_archive(A &a) { if(!kernel_reservations_.empty())throw std::runtime_error("DENSE_ARCHIVE_KERNEL_RESERVATION_UNSUPPORTED"); a(compute_lane_available_ps_,memory_lane_available_ps_,copy_lane_available_ps_,stream_available_ps_,executions_,submitted_task_ids_); }

    explicit DeviceResourceStateMachine(DeviceResourceProfile profile);

    TileSim::Core::ContractResult preflight_submit(const DeviceResourceTask &task) const noexcept;
    DeviceResourceStepResult submit(const DeviceResourceTask &task) noexcept;
    TileSim::Core::ResourceInvariantReport check_invariants(bool require_complete_kernels = false) const noexcept;
    const std::vector<DeviceTaskExecution> &executions() const noexcept;
    std::string boundary_state_json() const;
    void validate_snapshot_executions(const std::vector<DeviceTaskExecution>&,
                                      const std::map<std::string,std::string>&) const;

  private:
    struct SubmissionPlan {
        DeviceResourceProfile effective_profile;
        DeviceTaskExecution execution;
        double compute_efficiency = 0, memory_efficiency = 0, service_scale = 1,
               service_offset_ps = 0;
        std::string efficiency_source = "legacy_shape", calibration_source;
        std::string matrix_algorithm = "not_applicable";
        size_t compute_lane = 0;
        size_t memory_lane = 0;
        size_t copy_lane = 0;
        bool uses_compute = false;
        bool uses_memory = false;
        bool uses_copy = false;
        std::shared_ptr<const Core::KernelLaunchPlan> kernel_plan;
        uint64_t kernel_start_ps = 0, kernel_finish_ps = 0;
        bool new_kernel_launch = false;
    };

    struct KernelReservation {
        std::shared_ptr<const Core::KernelLaunchDescriptor> descriptor;
        std::shared_ptr<const Core::KernelLaunchPlan> plan;
        std::string stream_id, resource_lane;
        std::string request_id, model_execution_call_id;
        bool expanded = false;
        uint64_t start_ps = 0, finish_ps = 0;
        std::unordered_set<uint64_t> submitted_blocks;
    };
    TileSim::Core::ContractResult build_kernel_submission_plan(const DeviceResourceTask &,
                                                               SubmissionPlan &) const;

    TileSim::Core::ContractResult build_submission_plan(const DeviceResourceTask &task,
                                                        SubmissionPlan &plan) const noexcept;

    DeviceResourceProfile profile_;
    std::vector<uint64_t> compute_lane_available_ps_;
    std::vector<uint64_t> memory_lane_available_ps_;
    std::vector<uint64_t> copy_lane_available_ps_;
    std::map<std::string, uint64_t> stream_available_ps_;
    std::vector<DeviceTaskExecution> executions_;
    std::unordered_set<std::string> submitted_task_ids_;
    std::map<std::string, KernelReservation> kernel_reservations_;
};

std::string to_string(DeviceTaskKind kind);

} // namespace S4
} // namespace TileSim

#endif // TILESIM_S4_DEVICE_DEVICE_RESOURCE_STATE_MACHINE_H
