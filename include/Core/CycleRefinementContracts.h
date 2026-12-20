#ifndef TILESIM_CORE_CYCLE_REFINEMENT_CONTRACTS_H
#define TILESIM_CORE_CYCLE_REFINEMENT_CONTRACTS_H

#include "Core/PlatformContracts.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace TileSim {
namespace Core {

inline constexpr const char *kCycleBoundarySchemaVersion = "tilesim.cycle.boundary.v1";
inline constexpr const char *kCycleWindowSchemaVersion = "tilesim.cycle.window.v1";

enum class BoundaryRecoverability : std::uint8_t { Exact, Bounded, Unrecoverable };
enum class CycleWindowPhase : std::uint8_t { WarmUp, Measurement, Drain, Complete };

struct CycleToolchainIdentity {
    std::string backend_name;
    std::string backend_version;
    std::string rtl_source_hash;
    std::string build_manifest_hash;
};

struct CycleBoundaryState {
    std::string schema_version = kCycleBoundarySchemaVersion;
    std::string run_id;
    std::string attempt_id;
    std::string des_committed_event_digest;
    std::uint64_t boundary_time_ps = 0;
    std::string transfer_id;
    std::string flow_id;
    std::uint64_t total_bytes = 0;
    std::uint64_t accepted_bytes = 0;
    std::uint64_t delivered_bytes = 0;
    std::size_t virtual_channel_count = 0;
    std::size_t queue_capacity_flits = 0;
    std::vector<std::size_t> queue_occupancy_flits;
    std::vector<std::size_t> available_credits;
    std::vector<std::size_t> in_flight_flits;
    std::size_t round_robin_next_vc = 0;
    std::size_t link_pipeline_stages = 0;
    std::size_t link_pipeline_occupancy = 0;
    std::size_t receive_buffer_capacity_flits = 0;
    std::size_t receive_buffer_occupancy_flits = 0;
    std::size_t downstream_remaining_service_cycles = 0;
    std::string structural_state_hash;
    BoundaryRecoverability recoverability = BoundaryRecoverability::Unrecoverable;
    std::size_t sensitivity_variant_count = 0;
};

struct CycleWindowRequest {
    std::string schema_version = kCycleWindowSchemaVersion;
    std::string window_id;
    CycleBoundaryState boundary;
    CycleToolchainIdentity toolchain;
    std::uint64_t clock_period_ps = 0;
    std::size_t warm_up_cycles = 0;
    std::size_t measurement_cycles = 0;
    std::size_t drain_cycle_limit = 0;
    std::uint64_t timeout_ms = 0;
    bool capture_waveform = false;
    bool replay_arrivals_during_warmup = false;
};

struct CycleObservables {
    std::size_t elapsed_cycles = 0;
    std::uint64_t accepted_bytes = 0;
    std::uint64_t delivered_bytes = 0;
    std::vector<std::size_t> max_queue_occupancy_flits;
    std::size_t arbitration_grant_count = 0;
    std::size_t link_active_cycles = 0;
    std::size_t max_receive_buffer_occupancy_flits = 0;
    std::size_t credits_consumed = 0;
    std::size_t credits_returned = 0;
    std::size_t flow_control_stall_cycles = 0;
    std::vector<std::size_t> completion_cycles;
};

struct CycleSensitivityRange {
    std::size_t evaluated_variant_count = 0;
    std::size_t minimum_completion_cycle = 0;
    std::size_t maximum_completion_cycle = 0;
    std::uint64_t minimum_delivered_bytes = 0;
    std::uint64_t maximum_delivered_bytes = 0;
};

struct CycleWindowResult {
    ContractResult result;
    std::string window_id;
    CycleToolchainIdentity toolchain;
    CycleWindowPhase terminal_phase = CycleWindowPhase::WarmUp;
    CycleObservables observables;
    CycleSensitivityRange sensitivity;
    std::string waveform_artifact_id;
    std::string common_observables_digest;
};

struct CycleRefinementMessage {
    std::size_t virtual_channel = 0;
    std::uint64_t message_id = 0;
    std::size_t message_bytes = 0;
};

struct CycleRefinementCandidate {
    std::string target_backend;
    std::string domain_id;
    std::string source_endpoint;
    std::string destination_endpoint;
    CycleBoundaryState boundary;
    std::vector<CycleRefinementMessage> messages;
};

ContractResult validate_cycle_boundary_state(const CycleBoundaryState &state);
ContractResult validate_cycle_window_request(const CycleWindowRequest &request,
                                             bool backend_available);
std::string to_string(BoundaryRecoverability value);
std::string to_string(CycleWindowPhase value);
std::string to_json(const CycleBoundaryState &state);
std::string to_json(const CycleWindowResult &result);

} // namespace Core
} // namespace TileSim

#endif // TILESIM_CORE_CYCLE_REFINEMENT_CONTRACTS_H
