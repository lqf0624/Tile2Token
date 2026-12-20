#ifndef TILESIM_CORE_CALIBRATION_PROFILES_H
#define TILESIM_CORE_CALIBRATION_PROFILES_H

#include "Core/PlatformContracts.h"
#include "Core/SimulationTypes.h"

#include <array>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace TileSim {
namespace S4 {
struct DeviceResourceProfile;
}
namespace Fabric {
struct ModuleBindingSpec;
}
namespace S8 {
struct CalibrationAssetRecord;
struct RunManifest;
} // namespace S8
namespace Core {

inline constexpr const char *kDevicePerformanceProfileSchemaVersion =
    "tilesim.device-performance.profile.v1";
inline constexpr const char *kNetworkResourceProfileSchemaVersion =
    "tilesim.network-resource.profile.v1";

enum class ProfileSelectionKind { Exact, Interpolated, PortableFallback };

std::string to_string(ProfileSelectionKind kind);

// All fields are semantic matching keys.  Empty optional identity fields are
// not wildcards at selection time; a profile must explicitly declare the
// dimensions it claims to cover.
struct DeviceProfileCondition {
    std::string gpu_model;
    std::string device_id;
    std::string driver_version;
    std::string cuda_version;
    std::string runtime_version;
    std::string compiler_version;
    std::string model_id;
    std::string model_version;
    std::string engine_version;
    std::string dtype;
    std::string calibration_basis;
    std::string operator_family;
    std::string stage; // prefill or decode
    // Derived execution scope; empty is legacy, never a wildcard for a scoped request.
    std::string execution_signature;
    uint64_t m = 0;
    uint64_t n = 0;
    uint64_t k = 0;
    uint64_t sequence_length = 0;
    uint64_t heads = 0;
    uint64_t hidden_size = 0;
    uint64_t batch = 0;
    uint64_t concurrency = 0;
    uint64_t tp = 0;
    uint64_t ep = 0;
    bool competing = false;
    bool concurrent_streams = false;
};

// Windows are [query begin, query end, active KV context]; IDs/timing are excluded.
std::string attention_profile_execution_signature(
    const std::string &kernel_variant, std::vector<std::array<uint64_t, 3>> windows);

struct DevicePerformancePoint {
    std::string point_id;
    DeviceProfileCondition condition;
    uint64_t shape_min = 0;
    uint64_t shape_max = 0;
    double launch_overhead_ps = 0.0;
    double compute_service_ps = 0.0;
    double memory_service_ps = 0.0;
    double overlap_efficiency = 0.0;
    double service_scale = 1.0;
    std::string unit = "ps";
};

struct ProfileEvidenceBinding {
    std::string asset_id;
    std::string asset_sha256;
    TraceProvenance provenance;
};

struct DevicePerformanceProfile {
    std::string schema_version = kDevicePerformanceProfileSchemaVersion;
    std::string profile_id;
    std::string gpu_model;
    std::string device_id;
    std::string driver_version;
    std::string cuda_version;
    std::string runtime_version;
    std::string compiler_version;
    std::string model_id;
    std::string model_version;
    std::string engine_version;
    std::string dtype;
    std::vector<std::string> operator_families;
    std::vector<std::string> stages;
    double portable_peak_tflops = 0.0;
    double portable_memory_bandwidth_gbps = 0.0;
    double portable_copy_bandwidth_gbps = 0.0;
    double portable_launch_overhead_ps = 0.0;
    std::string calibration_basis;
    ProfileEvidenceBinding evidence;
    std::vector<DevicePerformancePoint> points;
};

struct DeviceProfileSelection {
    ContractResult result;
    ProfileSelectionKind kind = ProfileSelectionKind::PortableFallback;
    std::string profile_id;
    std::string calibration_basis;
    DeviceProfileCondition input;
    DevicePerformancePoint point;
    double service_scale = 1.0;
    double portable_peak_tflops = 0.0;
    double portable_memory_bandwidth_gbps = 0.0;
    double portable_copy_bandwidth_gbps = 0.0;
    double portable_launch_overhead_ps = 0.0;
    std::string reason;
    ProfileEvidenceBinding evidence;
};

ContractResult validate_device_performance_profile(const DevicePerformanceProfile &profile);
ContractResult validate_device_profile_ids(const std::vector<DevicePerformanceProfile> &profiles);
DeviceProfileSelection select_device_performance_profile(const DevicePerformanceProfile &profile,
                                                         const DeviceProfileCondition &input,
                                                         bool allow_portable_fallback = true);
// Owns an immutable copy: mutable callers cannot invalidate the one-time validation.
class PreparedDevicePerformanceProfile {
  public:
    explicit PreparedDevicePerformanceProfile(DevicePerformanceProfile profile);
    DeviceProfileSelection select(const DeviceProfileCondition &input,
                                  bool allow_portable_fallback = true) const;
  private:
    DevicePerformanceProfile profile_;
    ContractResult validation_;
};

ContractResult apply_device_performance_profile(const DeviceProfileSelection &selection,
                                                S4::DeviceResourceProfile &target);

struct NetworkProfileCondition {
    std::string domain_id;
    std::string domain_kind; // scale_up or scale_out
    std::string gpu_model;
    std::string node_topology;
    std::string topology_id;
    std::string link_id;
    std::string calibration_basis;
    std::string collective_type; // allreduce, allgather, or kv_handoff
    std::string algorithm;
    uint64_t message_bytes = 0;
    bool concurrent_streams = false;
    uint64_t concurrent_flow_count = 1;
    uint64_t collective_rounds = 1;
    bool kv_handoff = false;
};

struct NetworkTimingPoint {
    std::string point_id;
    NetworkProfileCondition condition;
    uint64_t message_min_bytes = 0;
    uint64_t message_max_bytes = 0;
    double serialization_ps = 0.0;
    double queueing_ps = 0.0;
    double propagation_ps = 0.0;
    double service_ps = 0.0;
    double completion_ps = 0.0;
    double backpressure_ps = 0.0;
    double effective_bandwidth_gbps = 0.0;
    std::string unit = "ps";
    std::string timing_scope = "unspecified"; // single_hop_transfer or collective_operation
};

struct NetworkResourceProfile {
    std::string schema_version = kNetworkResourceProfileSchemaVersion;
    std::string profile_id;
    std::string domain_id;
    std::string domain_kind;
    std::string gpu_model;
    std::string node_topology;
    std::string topology_id;
    std::string link_id;
    std::vector<std::string> supported_collectives;
    std::string calibration_basis;
    ProfileEvidenceBinding evidence;
    std::vector<NetworkTimingPoint> points;
};

struct NetworkProfileSelection {
    ContractResult result;
    ProfileSelectionKind kind = ProfileSelectionKind::PortableFallback;
    std::string profile_id;
    std::string calibration_basis;
    NetworkProfileCondition input;
    NetworkTimingPoint point;
    std::string reason;
    ProfileEvidenceBinding evidence;
};

ContractResult validate_network_resource_profile(const NetworkResourceProfile &profile);
ContractResult validate_network_profile_ids(const std::vector<NetworkResourceProfile> &profiles);
NetworkProfileSelection select_network_resource_profile(const NetworkResourceProfile &profile,
                                                        const NetworkProfileCondition &input,
                                                        bool allow_portable_fallback = true);

// Converts a validated selection into the existing Fabric binding contract.
// It is intentionally explicit: loading a profile never causes a module to
// reopen an asset or silently borrow another domain's parameters.
ContractResult apply_network_profile_to_binding(const NetworkProfileSelection &selection,
                                                Fabric::ModuleBindingSpec &binding);

struct ProfileRunBinding {
    std::string profile_id;
    std::string profile_schema_version;
    std::string asset_id;
    std::string asset_sha256;
    std::string run_id;
    std::string package_id;
    std::string experiment_id;
    std::string physical_run_id;
    TraceProvenance provenance;
    std::string effective_claim_scope;
};

ContractResult validate_profile_evidence_binding(const ProfileEvidenceBinding &binding,
                                                 const S8::CalibrationAssetRecord &asset,
                                                 const S8::RunManifest &manifest);
ProfileRunBinding bind_profile_to_run(const std::string &profile_id,
                                      const std::string &profile_schema_version,
                                      const ProfileEvidenceBinding &binding,
                                      const S8::CalibrationAssetRecord &asset,
                                      const S8::RunManifest &manifest, ContractResult &result);

std::string canonical_device_performance_profile(const DevicePerformanceProfile &profile);
std::string canonical_network_resource_profile(const NetworkResourceProfile &profile);

} // namespace Core
} // namespace TileSim

#endif // TILESIM_CORE_CALIBRATION_PROFILES_H
