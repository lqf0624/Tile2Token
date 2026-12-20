#include "Core/CycleRefinementContracts.h"
#include "Core/ExternalBackendContracts.h"
#include "Core/GpuParticipationContracts.h"

#include "Core/TextSupport.h"

#include <algorithm>
#include <limits>
#include <set>
#include <sstream>

namespace TileSim {
namespace Core {
namespace {

void add_error(ContractResult &result, const ErrorCategory category, const std::string &code,
               const std::string &message, const std::string &field_path,
               const bool retriable = false) {
    result.status = ResultStatus::Failed;
    result.errors.push_back({category, code, message, field_path, retriable});
}

std::string quote(const std::string &value) {
    return "\"" + escape_json_string(value) + "\"";
}

std::string size_array_json(const std::vector<std::size_t> &values) {
    std::ostringstream output;
    output << "[";
    for (std::size_t index = 0; index < values.size(); ++index) {
        if (index != 0) {
            output << ",";
        }
        output << values[index];
    }
    output << "]";
    return output.str();
}

bool contains(const std::vector<std::string> &values, const std::string &value) {
    return std::find(values.begin(), values.end(), value) != values.end();
}

bool required_gpu_identity_present(const GpuEnvironmentManifest &manifest) {
    return !manifest.environment_id.empty() && !manifest.physical_run_id.empty() &&
           !manifest.gpu_model.empty() && !manifest.gpu_uuid.empty() &&
           !manifest.driver_version.empty() && !manifest.cuda_runtime_version.empty() &&
           !manifest.inference_engine.empty() && !manifest.inference_engine_version.empty() &&
           !manifest.compiler.empty() && !manifest.compiler_version.empty() &&
           !manifest.communication_library.empty() &&
           !manifest.communication_library_version.empty();
}

} // namespace

ContractResult validate_cycle_boundary_state(const CycleBoundaryState &state) {
    ContractResult result = contract_success();
    if (state.schema_version != kCycleBoundarySchemaVersion) {
        add_error(result, ErrorCategory::ContractViolation, "CYCLE_BOUNDARY_SCHEMA_UNSUPPORTED",
                  "cycle boundary schema version is unsupported", "schema_version");
    }
    if (state.run_id.empty() || state.attempt_id.empty() ||
        state.des_committed_event_digest.empty()) {
        add_error(result, ErrorCategory::InvalidInput, "CYCLE_BOUNDARY_IDENTITY_MISSING",
                  "run, attempt, and DES digest identity are required", "run_id");
    }
    if (state.transfer_id.empty() || state.flow_id.empty()) {
        add_error(result, ErrorCategory::InvalidInput, "CYCLE_BOUNDARY_FLOW_IDENTITY_MISSING",
                  "transfer and flow identity are required", "transfer_id");
    }
    if (state.total_bytes == 0 || state.accepted_bytes > state.total_bytes ||
        state.delivered_bytes > state.accepted_bytes) {
        add_error(result, ErrorCategory::ContractViolation, "CYCLE_BOUNDARY_BYTE_PROGRESS_INVALID",
                  "byte progress must satisfy total >= accepted >= delivered", "total_bytes");
    }
    if (state.virtual_channel_count == 0 || state.queue_capacity_flits == 0 ||
        state.queue_occupancy_flits.size() != state.virtual_channel_count ||
        state.available_credits.size() != state.virtual_channel_count ||
        state.in_flight_flits.size() != state.virtual_channel_count) {
        add_error(result, ErrorCategory::ContractViolation, "CYCLE_BOUNDARY_VC_SHAPE_INVALID",
                  "VC state vectors must match a nonzero virtual-channel count",
                  "virtual_channel_count");
    } else {
        for (std::size_t vc = 0; vc < state.virtual_channel_count; ++vc) {
            if (state.queue_occupancy_flits[vc] > state.queue_capacity_flits ||
                state.available_credits[vc] > state.queue_capacity_flits) {
                add_error(result, ErrorCategory::ContractViolation,
                          "CYCLE_BOUNDARY_VC_CAPACITY_EXCEEDED",
                          "queue occupancy and credits must stay within declared capacity",
                          "queue_occupancy_flits");
                break;
            }
        }
        if (state.round_robin_next_vc >= state.virtual_channel_count) {
            add_error(result, ErrorCategory::ContractViolation,
                      "CYCLE_BOUNDARY_ARBITER_STATE_INVALID",
                      "round-robin cursor must reference an existing VC", "round_robin_next_vc");
        }
    }
    if (state.link_pipeline_stages == 0 ||
        state.link_pipeline_occupancy > state.link_pipeline_stages) {
        add_error(result, ErrorCategory::ContractViolation, "CYCLE_BOUNDARY_LINK_PIPELINE_INVALID",
                  "link occupancy must fit a nonzero link pipeline", "link_pipeline_occupancy");
    }
    if (state.receive_buffer_capacity_flits == 0 ||
        state.receive_buffer_occupancy_flits > state.receive_buffer_capacity_flits) {
        add_error(result, ErrorCategory::ContractViolation, "CYCLE_BOUNDARY_RX_CAPACITY_EXCEEDED",
                  "receive occupancy must fit a nonzero receive buffer",
                  "receive_buffer_occupancy_flits");
    }
    if (state.structural_state_hash.empty()) {
        add_error(result, ErrorCategory::InvalidInput, "CYCLE_BOUNDARY_STRUCTURE_HASH_MISSING",
                  "structural state hash is required", "structural_state_hash");
    }
    if (state.recoverability == BoundaryRecoverability::Unrecoverable) {
        add_error(result, ErrorCategory::UnsupportedFeature, "CYCLE_BOUNDARY_UNRECOVERABLE",
                  "the boundary does not contain enough state for RTL reconstruction",
                  "recoverability");
    } else if (state.recoverability == BoundaryRecoverability::Exact &&
               state.sensitivity_variant_count > 1) {
        add_error(result, ErrorCategory::ContractViolation, "CYCLE_BOUNDARY_EXACT_HAS_VARIANTS",
                  "an exact boundary cannot declare multiple initial-state variants",
                  "sensitivity_variant_count");
    } else if (state.recoverability == BoundaryRecoverability::Bounded &&
               state.sensitivity_variant_count < 2) {
        add_error(result, ErrorCategory::ContractViolation,
                  "CYCLE_BOUNDARY_BOUNDED_VARIANTS_MISSING",
                  "a bounded boundary requires at least two declared initial-state variants",
                  "sensitivity_variant_count");
    }
    return result;
}

ContractResult validate_cycle_window_request(const CycleWindowRequest &request,
                                             const bool backend_available) {
    ContractResult result = validate_cycle_boundary_state(request.boundary);
    if (request.schema_version != kCycleWindowSchemaVersion) {
        add_error(result, ErrorCategory::ContractViolation, "CYCLE_WINDOW_SCHEMA_UNSUPPORTED",
                  "cycle window schema version is unsupported", "schema_version");
    }
    if (request.window_id.empty()) {
        add_error(result, ErrorCategory::InvalidInput, "CYCLE_WINDOW_ID_MISSING",
                  "cycle window id is required", "window_id");
    }
    if (!backend_available) {
        add_error(result, ErrorCategory::DependencyUnavailable, "CYCLE_BACKEND_UNAVAILABLE",
                  "the requested RTL Cycle backend is unavailable", "toolchain.backend_name");
    }
    if (request.toolchain.backend_name != "verilator" ||
        request.toolchain.backend_version != "5.020-1" ||
        request.toolchain.rtl_source_hash.empty() ||
        request.toolchain.build_manifest_hash.empty()) {
        add_error(result, ErrorCategory::ContractViolation, "CYCLE_TOOLCHAIN_IDENTITY_INVALID",
                  "Verilator 5.020-1 and nonempty RTL/build hashes are required", "toolchain");
    }
    if (request.clock_period_ps == 0 || request.measurement_cycles == 0 ||
        request.drain_cycle_limit == 0 || request.timeout_ms == 0 ||
        request.timeout_ms > 86400000) {
        add_error(result, ErrorCategory::InvalidInput, "CYCLE_WINDOW_BUDGET_INVALID",
                  "clock period, measurement, and drain must be nonzero; timeout must be 1 ms "
                  "through 24 hours",
                  "measurement_cycles");
    }
    const auto maximum = std::numeric_limits<std::uint64_t>::max();
    if (request.warm_up_cycles > maximum - request.measurement_cycles ||
        request.drain_cycle_limit > maximum - request.measurement_cycles - request.warm_up_cycles ||
        (request.clock_period_ps != 0 &&
         request.warm_up_cycles + request.measurement_cycles + request.drain_cycle_limit >
             (maximum - request.boundary.boundary_time_ps) / request.clock_period_ps)) {
        add_error(result, ErrorCategory::InvalidInput, "CYCLE_WINDOW_TIME_OVERFLOW",
                  "cycle budget and absolute simulation time must not overflow", "clock_period_ps");
    }
    return result;
}

std::string to_string(const BoundaryRecoverability value) {
    switch (value) {
    case BoundaryRecoverability::Exact:
        return "exact";
    case BoundaryRecoverability::Bounded:
        return "bounded";
    case BoundaryRecoverability::Unrecoverable:
        return "unrecoverable";
    }
    return "unrecoverable";
}

std::string to_string(const CycleWindowPhase value) {
    switch (value) {
    case CycleWindowPhase::WarmUp:
        return "warm_up";
    case CycleWindowPhase::Measurement:
        return "measurement";
    case CycleWindowPhase::Drain:
        return "drain";
    case CycleWindowPhase::Complete:
        return "complete";
    }
    return "warm_up";
}

std::string to_json(const CycleBoundaryState &state) {
    std::ostringstream output;
    output << "{"
           << "\"schema_version\":" << quote(state.schema_version)
           << ",\"run_id\":" << quote(state.run_id) << ",\"attempt_id\":" << quote(state.attempt_id)
           << ",\"des_committed_event_digest\":" << quote(state.des_committed_event_digest)
           << ",\"boundary_time_ps\":\"" << state.boundary_time_ps << "\""
           << ",\"transfer_id\":" << quote(state.transfer_id)
           << ",\"flow_id\":" << quote(state.flow_id) << ",\"total_bytes\":\"" << state.total_bytes
           << "\""
           << ",\"accepted_bytes\":\"" << state.accepted_bytes << "\""
           << ",\"delivered_bytes\":\"" << state.delivered_bytes << "\""
           << ",\"virtual_channel_count\":" << state.virtual_channel_count
           << ",\"queue_capacity_flits\":" << state.queue_capacity_flits
           << ",\"queue_occupancy_flits\":" << size_array_json(state.queue_occupancy_flits)
           << ",\"available_credits\":" << size_array_json(state.available_credits)
           << ",\"in_flight_flits\":" << size_array_json(state.in_flight_flits)
           << ",\"round_robin_next_vc\":" << state.round_robin_next_vc
           << ",\"link_pipeline_stages\":" << state.link_pipeline_stages
           << ",\"link_pipeline_occupancy\":" << state.link_pipeline_occupancy
           << ",\"receive_buffer_capacity_flits\":" << state.receive_buffer_capacity_flits
           << ",\"receive_buffer_occupancy_flits\":" << state.receive_buffer_occupancy_flits
           << ",\"downstream_remaining_service_cycles\":"
           << state.downstream_remaining_service_cycles
           << ",\"structural_state_hash\":" << quote(state.structural_state_hash)
           << ",\"recoverability\":" << quote(to_string(state.recoverability))
           << ",\"sensitivity_variant_count\":" << state.sensitivity_variant_count << "}";
    return output.str();
}

std::string to_json(const CycleWindowResult &result) {
    std::ostringstream output;
    output << "{"
           << "\"status\":" << quote(to_string(result.result.status)) << ",\"errors\":[";
    for (std::size_t index = 0; index < result.result.errors.size(); ++index) {
        const auto &error = result.result.errors[index];
        if (index != 0) {
            output << ',';
        }
        output << "{\"category\":" << quote(to_string(error.category))
               << ",\"code\":" << quote(error.code) << ",\"message\":" << quote(error.message)
               << ",\"field_path\":" << quote(error.field_path)
               << ",\"retriable\":" << (error.retriable ? "true" : "false") << '}';
    }
    output << "]"
           << ",\"window_id\":" << quote(result.window_id)
           << ",\"backend_name\":" << quote(result.toolchain.backend_name)
           << ",\"backend_version\":" << quote(result.toolchain.backend_version)
           << ",\"terminal_phase\":" << quote(to_string(result.terminal_phase))
           << ",\"elapsed_cycles\":" << result.observables.elapsed_cycles
           << ",\"accepted_bytes\":\"" << result.observables.accepted_bytes << "\""
           << ",\"delivered_bytes\":\"" << result.observables.delivered_bytes << "\""
           << ",\"max_queue_occupancy_flits\":"
           << size_array_json(result.observables.max_queue_occupancy_flits)
           << ",\"arbitration_grant_count\":" << result.observables.arbitration_grant_count
           << ",\"link_active_cycles\":" << result.observables.link_active_cycles
           << ",\"max_receive_buffer_occupancy_flits\":"
           << result.observables.max_receive_buffer_occupancy_flits
           << ",\"credits_consumed\":" << result.observables.credits_consumed
           << ",\"credits_returned\":" << result.observables.credits_returned
           << ",\"flow_control_stall_cycles\":" << result.observables.flow_control_stall_cycles
           << ",\"completion_cycles\":" << size_array_json(result.observables.completion_cycles)
           << ",\"sensitivity_variant_count\":" << result.sensitivity.evaluated_variant_count
           << ",\"minimum_completion_cycle\":" << result.sensitivity.minimum_completion_cycle
           << ",\"maximum_completion_cycle\":" << result.sensitivity.maximum_completion_cycle
           << ",\"minimum_delivered_bytes\":\"" << result.sensitivity.minimum_delivered_bytes
           << "\""
           << ",\"maximum_delivered_bytes\":\"" << result.sensitivity.maximum_delivered_bytes
           << "\""
           << ",\"waveform_artifact_id\":" << quote(result.waveform_artifact_id)
           << ",\"common_observables_digest\":" << quote(result.common_observables_digest) << "}";
    return output.str();
}

ContractResult validate_gpu_environment_manifest(const GpuEnvironmentManifest &manifest) {
    ContractResult result = contract_success();
    if (manifest.schema_version != kGpuEnvironmentSchemaVersion) {
        add_error(result, ErrorCategory::ContractViolation, "GPU_ENV_SCHEMA_UNSUPPORTED",
                  "GPU environment schema version is unsupported", "schema_version");
    }
    if (!required_gpu_identity_present(manifest)) {
        add_error(
            result, ErrorCategory::InvalidInput, "GPU_ENV_IDENTITY_INCOMPLETE",
            "GPU, driver, runtime, engine, compiler, and communication identities are required",
            "environment_id");
    }
    if (manifest.warm_up_iterations == 0 || manifest.synchronization_method.empty() ||
        manifest.capture_start_ns >= manifest.capture_end_ns || manifest.clock_domain.empty()) {
        add_error(
            result, ErrorCategory::InvalidInput, "GPU_ENV_CAPTURE_WINDOW_INVALID",
            "warm-up, synchronization, clock domain, and a positive capture window are required",
            "capture_start_ns");
    }
    if (manifest.instrumentation_overhead_status.empty()) {
        add_error(result, ErrorCategory::InvalidInput, "GPU_ENV_OVERHEAD_STATUS_MISSING",
                  "instrumentation overhead must be measured or explicitly not_measured",
                  "instrumentation_overhead_status");
    }
    return result;
}

ContractResult validate_gpu_task_fragment(const GpuTaskFragment &fragment) {
    ContractResult result = contract_success();
    if (fragment.schema_version != kGpuTaskFragmentSchemaVersion) {
        add_error(result, ErrorCategory::ContractViolation, "GPU_TASK_SCHEMA_UNSUPPORTED",
                  "GPU task-fragment schema version is unsupported", "schema_version");
    }
    if (fragment.task_id.empty() || fragment.fragment_id.empty() ||
        fragment.operation_kind.empty() || fragment.shape.empty() || fragment.layout.empty() ||
        fragment.data_type.empty() || fragment.device_id.empty()) {
        add_error(result, ErrorCategory::InvalidInput, "GPU_TASK_STRUCTURE_INCOMPLETE",
                  "task identity, operation, shape, layout, dtype, and device are required",
                  "task_id");
    }
    if (std::any_of(fragment.shape.begin(), fragment.shape.end(),
                    [](const std::uint64_t dimension) { return dimension == 0; })) {
        add_error(result, ErrorCategory::InvalidInput, "GPU_TASK_SHAPE_INVALID",
                  "shape dimensions must be nonzero", "shape");
    }
    if (fragment.communication_bytes > 0 &&
        (fragment.communication_kind.empty() || fragment.communication_algorithm.empty() ||
         fragment.communication_participants.size() < 2)) {
        add_error(result, ErrorCategory::ContractViolation, "GPU_TASK_COMMUNICATION_INCOMPLETE",
                  "communication bytes require a kind, algorithm, and at least two participants",
                  "communication_bytes");
    }
    if (fragment.communication_bytes == 0 &&
        (!fragment.communication_kind.empty() || !fragment.communication_algorithm.empty() ||
         !fragment.communication_participants.empty())) {
        add_error(result, ErrorCategory::ContractViolation,
                  "GPU_TASK_ZERO_BYTE_COMMUNICATION_METADATA_INVALID",
                  "zero-byte tasks must not declare collective kind, algorithm, or participants",
                  "communication_bytes");
    }
    const std::set<std::string> ring_collectives = {"all_reduce", "all_gather", "reduce_scatter"};
    const std::set<std::string> direct_collectives = {"all_to_all", "sendrecv"};
    if (fragment.communication_bytes > 0 &&
        ((ring_collectives.count(fragment.communication_kind) != 0 &&
          fragment.communication_algorithm != "ring") ||
         (direct_collectives.count(fragment.communication_kind) != 0 &&
          fragment.communication_algorithm != "direct") ||
         (ring_collectives.count(fragment.communication_kind) == 0 &&
          direct_collectives.count(fragment.communication_kind) == 0))) {
        add_error(result, ErrorCategory::UnsupportedFeature,
                  "GPU_TASK_COLLECTIVE_LOWERING_UNSUPPORTED",
                  "GPU task communication kind and algorithm require a supported S5 lowering",
                  "communication_algorithm");
    }
    std::set<std::string> unique_participants;
    for (const auto &participant : fragment.communication_participants) {
        if (participant.empty() || !unique_participants.insert(participant).second) {
            add_error(result, ErrorCategory::InvalidInput, "GPU_TASK_PARTICIPANTS_INVALID",
                      "communication participants must be nonempty and unique",
                      "communication_participants");
            break;
        }
    }
    if (fragment.communication_bytes > 0 &&
        unique_participants.find(fragment.device_id) == unique_participants.end()) {
        add_error(
            result, ErrorCategory::ContractViolation, "GPU_TASK_EXECUTION_DEVICE_NOT_PARTICIPANT",
            "the execution device must be one of the communication participants", "device_id");
    }
    if (fragment.communication_bytes > 0 &&
        fragment.communication_bytes < fragment.communication_participants.size()) {
        add_error(result, ErrorCategory::InvalidInput, "GPU_TASK_COMMUNICATION_BYTES_TOO_SMALL",
                  "communication payload must provide at least one byte per participant",
                  "communication_bytes");
    }
    if (fragment.communication_bytes > 0 && fragment.communication_kind == "sendrecv" &&
        fragment.communication_participants.size() != 2) {
        add_error(result, ErrorCategory::UnsupportedFeature,
                  "GPU_TASK_COLLECTIVE_LOWERING_UNSUPPORTED",
                  "sendrecv direct lowering supports exactly two participants",
                  "communication_participants");
    }
    if (fragment.numerical_output_may_drive_simulation_semantics) {
        add_error(result, ErrorCategory::ContractViolation,
                  "GPU_TASK_NUMERICAL_OUTPUT_DRIVES_SEMANTICS",
                  "GPU numerical output must not drive simulation semantics",
                  "numerical_output_may_drive_simulation_semantics");
    }
    return result;
}

ContractResult validate_gpu_communication_demand_batch(const GpuCommunicationDemandBatch &batch) {
    ContractResult result = contract_success();
    if (batch.schema_version != kGpuCommunicationDemandBatchSchemaVersion) {
        add_error(result, ErrorCategory::ContractViolation,
                  "GPU_COMMUNICATION_BATCH_SCHEMA_UNSUPPORTED",
                  "GPU communication-demand batch schema version is unsupported", "schema_version");
    }
    if (batch.task_id.empty() || batch.communication_kind.empty() ||
        batch.communication_algorithm.empty() || batch.participants.size() < 2 ||
        batch.payload_bytes == 0 || batch.expected_wire_bytes == 0 || batch.rounds.empty()) {
        add_error(result, ErrorCategory::InvalidInput, "GPU_COMMUNICATION_BATCH_INCOMPLETE",
                  "task, collective, participants, byte totals, and rounds are required", "batch");
    }
    std::set<std::string> participants;
    for (const auto &participant : batch.participants) {
        if (participant.empty() || !participants.insert(participant).second) {
            add_error(result, ErrorCategory::InvalidInput,
                      "GPU_COMMUNICATION_BATCH_PARTICIPANTS_INVALID",
                      "batch participants must be nonempty and unique", "participants");
            break;
        }
    }

    const bool ring_collective =
        (batch.communication_kind == "all_reduce" || batch.communication_kind == "all_gather" ||
         batch.communication_kind == "reduce_scatter") &&
        batch.communication_algorithm == "ring";
    const bool direct_collective =
        (batch.communication_kind == "all_to_all" || batch.communication_kind == "sendrecv") &&
        batch.communication_algorithm == "direct";
    if (!ring_collective && !direct_collective) {
        add_error(result, ErrorCategory::UnsupportedFeature,
                  "GPU_COMMUNICATION_BATCH_COLLECTIVE_UNSUPPORTED",
                  "communication batch kind and algorithm are unsupported",
                  "communication_algorithm");
    }
    if (batch.communication_kind == "sendrecv" && batch.participants.size() != 2) {
        add_error(result, ErrorCategory::UnsupportedFeature,
                  "GPU_COMMUNICATION_BATCH_COLLECTIVE_UNSUPPORTED",
                  "sendrecv batches require exactly two participants", "participants");
    }
    std::size_t expected_round_count = 0;
    if (batch.participants.size() >= 2 && (ring_collective || direct_collective)) {
        expected_round_count =
            batch.communication_kind == "all_reduce"
                ? 2 * (batch.participants.size() - 1)
                : (batch.communication_kind == "sendrecv" ? 1 : batch.participants.size() - 1);
        if (batch.rounds.size() != expected_round_count) {
            add_error(result, ErrorCategory::ContractViolation,
                      "GPU_COMMUNICATION_BATCH_ROUND_COUNT_MISMATCH",
                      "collective batch round count does not match its S5 lowering semantics",
                      "rounds");
        }
    }

    std::set<std::string> demand_ids;
    std::uint64_t observed_wire_bytes = 0;
    for (std::size_t round_index = 0; round_index < batch.rounds.size(); ++round_index) {
        const auto &round = batch.rounds[round_index];
        if (round.round_index != round_index || round.demands.empty()) {
            add_error(result, ErrorCategory::ContractViolation,
                      "GPU_COMMUNICATION_BATCH_ROUND_INVALID",
                      "rounds must be nonempty and indexed consecutively from zero", "rounds");
            continue;
        }
        if (round.demands.size() != batch.participants.size()) {
            add_error(result, ErrorCategory::ContractViolation,
                      "GPU_COMMUNICATION_BATCH_FLOW_COUNT_MISMATCH",
                      "each round requires one flow per participant", "rounds");
        }
        std::set<std::string> round_sources;
        std::uint64_t round_bytes = 0;
        for (const auto &demand : round.demands) {
            const bool identity_invalid =
                demand.header.contract_kind != "communication_demand" ||
                demand.header.object_id != demand.demand_id || demand.demand_id.empty() ||
                demand.resource_operation_id.empty() || !demand_ids.insert(demand.demand_id).second;
            const bool provenance_invalid =
                demand.header.source_mode != TraceSourceMode::RealTrace ||
                demand.header.gpu_participation_mode != GpuParticipationMode::GpuInLoop ||
                demand.header.fidelity_tier != FidelityTier::DES;
            const bool transfer_invalid =
                participants.find(demand.source_endpoint) == participants.end() ||
                participants.find(demand.destination_endpoint) == participants.end() ||
                demand.source_endpoint == demand.destination_endpoint || demand.bytes == 0;
            if (identity_invalid || provenance_invalid || transfer_invalid) {
                add_error(result, ErrorCategory::ContractViolation,
                          "GPU_COMMUNICATION_BATCH_DEMAND_INVALID",
                          "each demand requires unique identity, real GPU-in-loop provenance, "
                          "DES fidelity, participant endpoints, and positive bytes",
                          demand.demand_id);
                continue;
            }
            const auto source = std::find(batch.participants.begin(), batch.participants.end(),
                                          demand.source_endpoint);
            const std::size_t source_index =
                static_cast<std::size_t>(std::distance(batch.participants.begin(), source));
            const std::size_t destination_offset =
                batch.communication_kind == "all_to_all" ? round_index + 1 : 1;
            const std::string &expected_destination =
                batch.participants[(source_index + destination_offset) % batch.participants.size()];
            const std::uint64_t base_flow_bytes =
                batch.payload_bytes / static_cast<std::uint64_t>(batch.participants.size());
            const std::uint64_t remainder =
                batch.payload_bytes % static_cast<std::uint64_t>(batch.participants.size());
            const std::uint64_t expected_flow_bytes =
                base_flow_bytes + (source_index < remainder ? 1 : 0);
            const std::string expected_operation_id = batch.task_id +
                                                      "::" + batch.communication_kind +
                                                      "::" + batch.communication_algorithm;
            if (!round_sources.insert(demand.source_endpoint).second ||
                demand.destination_endpoint != expected_destination ||
                demand.bytes != expected_flow_bytes ||
                demand.resource_operation_id != expected_operation_id) {
                add_error(result, ErrorCategory::ContractViolation,
                          "GPU_COMMUNICATION_BATCH_FLOW_SEMANTICS_MISMATCH",
                          "flow source, destination, bytes, and operation identity must match "
                          "the declared collective round",
                          demand.demand_id);
                continue;
            }
            if (round_bytes > std::numeric_limits<std::uint64_t>::max() - demand.bytes) {
                add_error(result, ErrorCategory::InvalidInput,
                          "GPU_COMMUNICATION_BATCH_BYTE_OVERFLOW",
                          "round byte accounting overflowed uint64", demand.demand_id);
                continue;
            }
            round_bytes += demand.bytes;
        }
        if (round_bytes != batch.payload_bytes) {
            add_error(result, ErrorCategory::ContractViolation,
                      "GPU_COMMUNICATION_BATCH_ROUND_BYTES_MISMATCH",
                      "each collective round must conserve the declared payload bytes", "rounds");
        }
        if (observed_wire_bytes > std::numeric_limits<std::uint64_t>::max() - round_bytes) {
            add_error(result, ErrorCategory::InvalidInput, "GPU_COMMUNICATION_BATCH_BYTE_OVERFLOW",
                      "wire-byte accounting overflowed uint64", "expected_wire_bytes");
        } else {
            observed_wire_bytes += round_bytes;
        }
    }
    if (observed_wire_bytes != batch.expected_wire_bytes) {
        add_error(result, ErrorCategory::ContractViolation,
                  "GPU_COMMUNICATION_BATCH_WIRE_BYTES_MISMATCH",
                  "the flattened demands must conserve the declared total wire bytes",
                  "expected_wire_bytes");
    }
    return result;
}

GpuCommunicationLoweringResult lower_gpu_task_communication(const GpuTaskFragment &fragment) {
    GpuCommunicationLoweringResult lowering;
    lowering.result = validate_gpu_task_fragment(fragment);
    if (!lowering.result.succeeded() || fragment.communication_bytes == 0) {
        return lowering;
    }

    const std::size_t participant_count = fragment.communication_participants.size();
    const std::size_t round_count =
        fragment.communication_kind == "all_reduce"
            ? 2 * (participant_count - 1)
            : (fragment.communication_kind == "sendrecv" ? 1 : participant_count - 1);
    if (round_count > std::numeric_limits<std::uint64_t>::max() / fragment.communication_bytes) {
        lowering.result = contract_fail_closed(
            ErrorCategory::InvalidInput, "GPU_COMMUNICATION_BATCH_BYTE_OVERFLOW",
            "collective wire-byte accounting overflowed uint64", "communication_bytes");
        return lowering;
    }

    lowering.batch.task_id = fragment.task_id;
    lowering.batch.communication_kind = fragment.communication_kind;
    lowering.batch.communication_algorithm = fragment.communication_algorithm;
    lowering.batch.participants = fragment.communication_participants;
    lowering.batch.payload_bytes = fragment.communication_bytes;
    lowering.batch.expected_wire_bytes =
        static_cast<std::uint64_t>(round_count) * fragment.communication_bytes;
    const std::uint64_t base_flow_bytes =
        fragment.communication_bytes / static_cast<std::uint64_t>(participant_count);
    const std::uint64_t remainder =
        fragment.communication_bytes % static_cast<std::uint64_t>(participant_count);

    lowering.batch.rounds.reserve(round_count);
    for (std::size_t round_index = 0; round_index < round_count; ++round_index) {
        GpuCommunicationRound round;
        round.round_index = round_index;
        round.demands.reserve(participant_count);
        for (std::size_t source_index = 0; source_index < participant_count; ++source_index) {
            const std::size_t destination_offset =
                fragment.communication_kind == "all_to_all" ? round_index + 1 : 1;
            CommunicationDemandContract demand;
            demand.header.contract_kind = "communication_demand";
            demand.header.object_id = fragment.fragment_id + "::communication::round" +
                                      std::to_string(round_index) + "::flow" +
                                      std::to_string(source_index);
            demand.header.source_mode = TraceSourceMode::RealTrace;
            demand.header.gpu_participation_mode = GpuParticipationMode::GpuInLoop;
            demand.header.fidelity_tier = FidelityTier::DES;
            demand.header.evidence_grade = EvidenceGrade::SyntheticConsistency;
            demand.demand_id = demand.header.object_id;
            demand.resource_operation_id = fragment.task_id + "::" + fragment.communication_kind +
                                           "::" + fragment.communication_algorithm;
            demand.source_endpoint = fragment.communication_participants[source_index];
            demand.destination_endpoint =
                fragment.communication_participants[(source_index + destination_offset) %
                                                    participant_count];
            demand.bytes = base_flow_bytes + (source_index < remainder ? 1 : 0);
            round.demands.push_back(std::move(demand));
        }
        lowering.batch.rounds.push_back(std::move(round));
    }
    lowering.result = validate_gpu_communication_demand_batch(lowering.batch);
    return lowering;
}

ContractResult validate_gpu_execution_receipt(const GpuParticipationRequest &request,
                                              const GpuExecutionReceipt &receipt,
                                              const std::string &expected_adapter_id) {
    ContractResult result = contract_success();
    if (receipt.schema_version != kGpuExecutionReceiptSchemaVersion || receipt.adapter_id.empty()) {
        add_error(result, ErrorCategory::ContractViolation, "GPU_EXECUTION_RECEIPT_INVALID",
                  "execution receipt schema and adapter identity are required", "receipt");
    }
    if (expected_adapter_id.empty()) {
        add_error(result, ErrorCategory::ContractViolation, "GPU_EXECUTION_ADAPTER_ID_INVALID",
                  "the expected execution-adapter identity must be nonempty",
                  "expected_adapter_id");
    } else if (receipt.adapter_id != expected_adapter_id) {
        add_error(result, ErrorCategory::ContractViolation,
                  "GPU_EXECUTION_RECEIPT_ADAPTER_MISMATCH",
                  "execution receipt adapter identity must match the invoked adapter",
                  "receipt.adapter_id");
    }
    if (!request.has_environment_manifest || !request.has_task_fragment ||
        receipt.physical_run_id != request.environment.physical_run_id ||
        receipt.task_id != request.task.task_id || receipt.device_id != request.task.device_id) {
        add_error(result, ErrorCategory::ContractViolation,
                  "GPU_EXECUTION_RECEIPT_IDENTITY_MISMATCH",
                  "execution receipt must match the requested physical run, task, and device",
                  "receipt.task_id");
    }
    if (receipt.execution_start_ns >= receipt.execution_end_ns || !receipt.synchronized) {
        add_error(result, ErrorCategory::ContractViolation,
                  "GPU_EXECUTION_RECEIPT_COMPLETION_INVALID",
                  "execution receipt requires a positive synchronized execution window",
                  "receipt.execution_end_ns");
    }
    if (!request.has_environment_manifest || receipt.clock_domain.empty() ||
        receipt.clock_domain != request.environment.clock_domain ||
        receipt.execution_start_ns < request.environment.capture_start_ns ||
        receipt.execution_end_ns > request.environment.capture_end_ns) {
        add_error(result, ErrorCategory::ContractViolation,
                  "GPU_EXECUTION_RECEIPT_CONTEXT_MISMATCH",
                  "execution receipt clock and window must be contained by the GPU environment",
                  "receipt.clock_domain");
    }
    if (receipt.numerical_output_used_for_simulation) {
        add_error(result, ErrorCategory::ContractViolation,
                  "GPU_EXECUTION_NUMERICAL_OUTPUT_DRIVES_SEMANTICS",
                  "GPU numerical output must not drive simulation semantics",
                  "receipt.numerical_output_used_for_simulation");
    }
    return result;
}

ContractResult validate_gpu_network_observation(const GpuNetworkObservation &observation) {
    ContractResult result = contract_success();
    if (observation.schema_version != kGpuObservationSchemaVersion) {
        add_error(result, ErrorCategory::ContractViolation, "GPU_OBSERVATION_SCHEMA_UNSUPPORTED",
                  "GPU network-observation schema version is unsupported", "schema_version");
    }
    if (observation.observation_id.empty() || observation.physical_run_id.empty() ||
        observation.task_id.empty() || observation.clock_domain.empty() ||
        observation.observed_start_ns >= observation.observed_end_ns) {
        add_error(result, ErrorCategory::InvalidInput, "GPU_OBSERVATION_IDENTITY_INVALID",
                  "observation identity, clock domain, and positive window are required",
                  "observation_id");
    }
    if (observation.may_drive_simulated_network_completion) {
        add_error(result, ErrorCategory::ContractViolation, "GPU_OBSERVATION_FEEDBACK_FORBIDDEN",
                  "real network observations must remain in the independent evidence channel",
                  "may_drive_simulated_network_completion");
    }
    return result;
}

ContractResult validate_gpu_observation_context(const GpuParticipationRequest &request,
                                                const GpuNetworkObservation &observation) {
    ContractResult result = validate_gpu_network_observation(observation);
    if (!request.has_environment_manifest ||
        observation.physical_run_id != request.environment.physical_run_id ||
        observation.clock_domain != request.environment.clock_domain ||
        observation.observed_start_ns < request.environment.capture_start_ns ||
        observation.observed_end_ns > request.environment.capture_end_ns) {
        add_error(result, ErrorCategory::ContractViolation, "GPU_OBSERVATION_CONTEXT_MISMATCH",
                  "observation run, clock, and capture window must match the GPU environment",
                  "observation");
    }
    if (request.mode == GpuParticipationMode::GpuInLoop &&
        (!request.has_task_fragment || observation.task_id != request.task.task_id)) {
        add_error(result, ErrorCategory::ContractViolation, "GPU_OBSERVATION_TASK_MISMATCH",
                  "gpu_in_loop observations must reference the executed task fragment",
                  "observation.task_id");
    }
    return result;
}

ContractResult validate_gpu_participation_request(const GpuParticipationRequest &request) {
    ContractResult result = contract_success();
    if (request.mode == GpuParticipationMode::GpuFree) {
        if (request.has_task_fragment || request.has_environment_manifest) {
            add_error(result, ErrorCategory::ContractViolation, "GPU_FREE_EXTERNAL_INPUT_FORBIDDEN",
                      "gpu_free requests must not depend on GPU environment or task fragments",
                      "mode");
        }
        return result;
    }
    if (request.mode == GpuParticipationMode::GpuInLoop && !request.hardware_available) {
        add_error(result, ErrorCategory::DependencyUnavailable, "GPU_HARDWARE_UNAVAILABLE",
                  "gpu_in_loop requires real GPU hardware", "hardware_available");
    }
    if (!request.has_environment_manifest) {
        add_error(result, ErrorCategory::InvalidInput, "GPU_ENV_MANIFEST_REQUIRED",
                  "GPU-assisted and GPU-in-loop modes require an environment manifest",
                  "environment");
    } else {
        const ContractResult environment_result =
            validate_gpu_environment_manifest(request.environment);
        for (const ContractError &error : environment_result.errors) {
            add_error(result, error.category, error.code, error.message,
                      "environment." + error.field_path, error.retriable);
        }
    }
    if (request.mode == GpuParticipationMode::GpuInLoop) {
        if (!request.has_task_fragment) {
            add_error(result, ErrorCategory::InvalidInput, "GPU_TASK_FRAGMENT_REQUIRED",
                      "gpu_in_loop requires an immutable GPU task fragment", "task");
        } else {
            const ContractResult task_result = validate_gpu_task_fragment(request.task);
            for (const ContractError &error : task_result.errors) {
                add_error(result, error.category, error.code, error.message,
                          "task." + error.field_path, error.retriable);
            }
        }
    } else if (request.has_task_fragment) {
        add_error(
            result, ErrorCategory::ContractViolation, "GPU_ASSISTED_TASK_FRAGMENT_FORBIDDEN",
            "gpu_assisted_trace imports observations and must not execute a GPU task fragment",
            "task");
    }
    return result;
}

std::string to_json(const GpuEnvironmentManifest &manifest) {
    std::ostringstream output;
    output << "{"
           << "\"schema_version\":" << quote(manifest.schema_version)
           << ",\"environment_id\":" << quote(manifest.environment_id)
           << ",\"physical_run_id\":" << quote(manifest.physical_run_id)
           << ",\"gpu_model\":" << quote(manifest.gpu_model)
           << ",\"gpu_uuid\":" << quote(manifest.gpu_uuid)
           << ",\"driver_version\":" << quote(manifest.driver_version)
           << ",\"cuda_runtime_version\":" << quote(manifest.cuda_runtime_version)
           << ",\"inference_engine\":" << quote(manifest.inference_engine)
           << ",\"inference_engine_version\":" << quote(manifest.inference_engine_version)
           << ",\"compiler\":" << quote(manifest.compiler)
           << ",\"compiler_version\":" << quote(manifest.compiler_version)
           << ",\"communication_library\":" << quote(manifest.communication_library)
           << ",\"communication_library_version\":" << quote(manifest.communication_library_version)
           << ",\"warm_up_iterations\":" << manifest.warm_up_iterations
           << ",\"synchronization_method\":" << quote(manifest.synchronization_method)
           << ",\"capture_start_ns\":\"" << manifest.capture_start_ns << "\""
           << ",\"capture_end_ns\":\"" << manifest.capture_end_ns << "\""
           << ",\"clock_domain\":" << quote(manifest.clock_domain)
           << ",\"instrumentation_overhead_status\":"
           << quote(manifest.instrumentation_overhead_status) << "}";
    return output.str();
}

std::string to_json(const GpuNetworkObservation &observation) {
    std::ostringstream output;
    output << "{"
           << "\"schema_version\":" << quote(observation.schema_version)
           << ",\"observation_id\":" << quote(observation.observation_id)
           << ",\"physical_run_id\":" << quote(observation.physical_run_id)
           << ",\"task_id\":" << quote(observation.task_id)
           << ",\"clock_domain\":" << quote(observation.clock_domain) << ",\"observed_start_ns\":\""
           << observation.observed_start_ns << "\""
           << ",\"observed_end_ns\":\"" << observation.observed_end_ns << "\""
           << ",\"observed_bytes\":\"" << observation.observed_bytes << "\""
           << ",\"dropped_record_count\":" << observation.dropped_record_count
           << ",\"truncated\":" << (observation.truncated ? "true" : "false")
           << ",\"may_drive_simulated_network_completion\":"
           << (observation.may_drive_simulated_network_completion ? "true" : "false") << "}";
    return output.str();
}

ContractResult validate_external_backend_request(const ExternalBackendDescriptor &descriptor,
                                                 const ExternalBackendRequest &request) {
    ContractResult result = contract_success();
    if (descriptor.schema_version != kExternalBackendSchemaVersion ||
        request.schema_version != kExternalBackendSchemaVersion) {
        add_error(result, ErrorCategory::ContractViolation, "EXTERNAL_BACKEND_SCHEMA_UNSUPPORTED",
                  "external backend envelope schema version is unsupported", "schema_version");
    }
    if (!descriptor.available) {
        add_error(result, ErrorCategory::DependencyUnavailable, "EXTERNAL_BACKEND_UNAVAILABLE",
                  descriptor.unavailable_reason.empty() ? "external backend is unavailable"
                                                        : descriptor.unavailable_reason,
                  "backend_id");
    }
    if (request.backend_id.empty() || request.backend_id != descriptor.backend_id ||
        request.required_backend_version != descriptor.backend_version) {
        add_error(result, ErrorCategory::ContractViolation, "EXTERNAL_BACKEND_IDENTITY_MISMATCH",
                  "backend id and exact version must match the descriptor", "backend_id");
    }
    if (!contains(descriptor.supported_request_schemas, request.request_schema) ||
        !contains(descriptor.supported_result_schemas, request.result_schema)) {
        add_error(result, ErrorCategory::UnsupportedFeature,
                  "EXTERNAL_BACKEND_PAYLOAD_SCHEMA_UNSUPPORTED",
                  "requested input or result schema is unsupported", "request_schema");
    }
    if (request.run_id.empty() || request.attempt_id.empty() || request.object_id.empty() ||
        request.phase_id.empty() || request.input_bytes == 0 || request.timeout_ms == 0) {
        add_error(result, ErrorCategory::InvalidInput, "EXTERNAL_BACKEND_REQUEST_INCOMPLETE",
                  "identity, nonzero bytes, and timeout are required", "run_id");
    }
    return result;
}

ContractResult validate_external_backend_result(const ExternalBackendDescriptor &descriptor,
                                                const ExternalBackendRequest &request,
                                                const ExternalBackendResult &backend_result) {
    ContractResult result = validate_external_backend_request(descriptor, request);
    if (backend_result.schema_version != kExternalBackendSchemaVersion ||
        backend_result.result_schema != request.result_schema) {
        add_error(result, ErrorCategory::ContractViolation,
                  "EXTERNAL_BACKEND_RESULT_SCHEMA_MISMATCH",
                  "backend result schema does not match the request", "result_schema");
    }
    if (backend_result.backend_id != request.backend_id ||
        backend_result.backend_version != request.required_backend_version ||
        backend_result.run_id != request.run_id ||
        backend_result.attempt_id != request.attempt_id ||
        backend_result.object_id != request.object_id ||
        backend_result.phase_id != request.phase_id) {
        add_error(result, ErrorCategory::ContractViolation,
                  "EXTERNAL_BACKEND_RESULT_IDENTITY_MISMATCH",
                  "backend result identity must match the request", "backend_id");
    }
    if (backend_result.timed_out) {
        add_error(result, ErrorCategory::DependencyUnavailable, "EXTERNAL_BACKEND_TIMEOUT",
                  "external backend exceeded its execution deadline", "timed_out", true);
    }
    if (backend_result.exit_code != 0) {
        add_error(result, ErrorCategory::InternalFailure, "EXTERNAL_BACKEND_NONZERO_EXIT",
                  "external backend returned a nonzero exit code", "exit_code");
    }
    if (!backend_result.completed) {
        add_error(result, ErrorCategory::ContractViolation, "EXTERNAL_BACKEND_COMPLETION_MISSING",
                  "external backend did not report completion", "completed");
    }
    if (backend_result.start_time_ps < request.start_time_ps ||
        backend_result.finish_time_ps < backend_result.start_time_ps) {
        add_error(result, ErrorCategory::ContractViolation, "EXTERNAL_BACKEND_TIME_NON_MONOTONIC",
                  "backend result times must be monotonic and not precede the request",
                  "finish_time_ps");
    }
    if (backend_result.completed_bytes != request.input_bytes) {
        add_error(result, ErrorCategory::ContractViolation,
                  "EXTERNAL_BACKEND_BYTE_CONSERVATION_FAILED",
                  "completed bytes must equal requested bytes", "completed_bytes");
    }
    if (backend_result.consumed_credits != backend_result.returned_credits ||
        backend_result.consumed_credits != request.input_credits) {
        add_error(result, ErrorCategory::ContractViolation,
                  "EXTERNAL_BACKEND_CREDIT_CONSERVATION_FAILED",
                  "consumed and returned credits must equal the declared input credit budget",
                  "returned_credits");
    }
    return result;
}

} // namespace Core
} // namespace TileSim
