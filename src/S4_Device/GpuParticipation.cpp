#include "S4_Device/GpuParticipation.h"

#include "Core/RuntimeCapabilities.h"

#include <utility>

namespace TileSim {
namespace Device {

namespace {

void mark_partial_commit(GpuParticipationExecutionResult &execution, Core::ContractResult failure,
                         const std::string &field_path) {
    for (auto &error : failure.errors) {
        error.retriable = false;
    }
    failure.errors.push_back(
        {Core::ErrorCategory::InternalFailure, "GPU_PARTICIPATION_PARTIAL_COMMIT",
         "physical GPU execution completed, but a required post-execution commit failed; "
         "retrying the same task as a new physical execution is unsafe",
         field_path, false});
    execution.result = std::move(failure);
    execution.commit_state = GpuParticipationCommitState::PartiallyCommitted;
    execution.retry_safe = false;
}

GpuParticipationExecutionResult commit_completed_gpu_execution(
    const Core::GpuParticipationRequest &request, const Core::GpuNetworkObservation *observation,
    const std::string &expected_adapter_id, const Core::GpuExecutionReceipt &receipt,
    const std::shared_ptr<Core::IGpuCommunicationDemandSink> &communication_sink,
    const std::shared_ptr<Core::IGpuObservationEvidenceSink> &observation_sink,
    GpuParticipationExecutionResult execution) {
    execution.commit_state = GpuParticipationCommitState::PhysicalExecutionCommitted;
    execution.retry_safe = false;
    const Core::ContractResult receipt_result =
        Core::validate_gpu_execution_receipt(request, receipt, expected_adapter_id);
    if (!receipt_result.succeeded()) {
        mark_partial_commit(execution, receipt_result, "execution_receipt");
        return execution;
    }
    execution.execution_receipt_emitted = true;
    execution.execution_receipt = receipt;

    if (observation != nullptr) {
        if (!observation_sink) {
            mark_partial_commit(
                execution,
                Core::contract_fail_closed(
                    Core::ErrorCategory::DependencyUnavailable,
                    "GPU_OBSERVATION_EVIDENCE_SINK_UNAVAILABLE",
                    "completed GPU execution requires an independent S8 evidence sink",
                    "observation_sink"),
                "observation_sink");
            return execution;
        }
        const Core::ContractResult sink_result = observation_sink->ingest(*observation);
        if (!sink_result.succeeded()) {
            mark_partial_commit(execution, sink_result, "observation_sink");
            return execution;
        }
        execution.independent_observation_evidence_emitted = true;
        execution.independent_observation_evidence = *observation;
    }

    if (request.task.communication_bytes == 0) {
        execution.commit_state = GpuParticipationCommitState::FullyCommitted;
        return execution;
    }
    if (!communication_sink) {
        mark_partial_commit(
            execution,
            Core::contract_fail_closed(
                Core::ErrorCategory::DependencyUnavailable,
                "GPU_COMMUNICATION_DEMAND_SINK_UNAVAILABLE",
                "completed GPU execution requires an S7/S5-to-S6 simulation demand sink",
                "communication_sink"),
            "communication_sink");
        return execution;
    }
    const Core::ContractResult sink_result =
        communication_sink->ingest(execution.communication_demand_batch);
    if (!sink_result.succeeded()) {
        mark_partial_commit(execution, sink_result, "communication_sink");
        return execution;
    }
    execution.communication_demand_emitted = true;
    execution.communication_network_execution_completed = true;
    execution.commit_state = GpuParticipationCommitState::FullyCommitted;
    return execution;
}

} // namespace

GpuParticipationExecutor::GpuParticipationExecutor(
    std::shared_ptr<IGpuTaskExecutionAdapter> execution_adapter,
    std::shared_ptr<Core::IGpuCommunicationDemandSink> communication_sink,
    std::shared_ptr<Core::IGpuObservationEvidenceSink> observation_sink)
    : execution_adapter_(std::move(execution_adapter)),
      communication_sink_(std::move(communication_sink)),
      observation_sink_(std::move(observation_sink)) {}

GpuParticipationExecutionResult
GpuParticipationExecutor::execute(const Core::GpuParticipationRequest &request,
                                  const Core::GpuNetworkObservation *observation) const {
    GpuParticipationExecutionResult execution;
    execution.mode = request.mode;
    execution.result = Core::validate_gpu_participation_request(request);
    if (!execution.result.succeeded()) {
        return execution;
    }

    if (request.mode == Core::GpuParticipationMode::GpuFree) {
        if (observation != nullptr) {
            execution.result = Core::contract_fail_closed(
                Core::ErrorCategory::ContractViolation, "GPU_FREE_OBSERVATION_FORBIDDEN",
                "gpu_free execution cannot import real GPU network observations", "observation");
        }
        return execution;
    }

    if (request.mode == Core::GpuParticipationMode::GpuAssistedTrace && observation == nullptr) {
        execution.result = Core::contract_fail_closed(
            Core::ErrorCategory::InvalidInput, "GPU_ASSISTED_OBSERVATION_REQUIRED",
            "gpu_assisted_trace requires a captured observation evidence record", "observation");
        return execution;
    }

    if (observation != nullptr) {
        const Core::ContractResult observation_result =
            Core::validate_gpu_observation_context(request, *observation);
        if (!observation_result.succeeded()) {
            execution.result = observation_result;
            return execution;
        }
    }

    if (request.mode == Core::GpuParticipationMode::GpuInLoop) {
        const Core::RuntimeCapabilities capabilities = Core::discover_runtime_capabilities();
        if (!capabilities.gpu_hardware.available) {
            execution.result = Core::contract_fail_closed(
                Core::ErrorCategory::DependencyUnavailable, "GPU_HARDWARE_UNAVAILABLE",
                capabilities.gpu_hardware.reason.empty()
                    ? "real GPU hardware was not discovered at runtime"
                    : capabilities.gpu_hardware.reason,
                "runtime_capabilities.gpu_hardware");
            return execution;
        }
    }

    if (observation != nullptr && request.mode != Core::GpuParticipationMode::GpuInLoop) {
        if (!observation_sink_) {
            execution.result = Core::contract_fail_closed(
                Core::ErrorCategory::DependencyUnavailable,
                "GPU_OBSERVATION_EVIDENCE_SINK_UNAVAILABLE",
                "real GPU network observations require an independent S8 evidence sink",
                "observation_sink");
            return execution;
        }
        const Core::ContractResult sink_result = observation_sink_->ingest(*observation);
        if (!sink_result.succeeded()) {
            execution.result = sink_result;
            return execution;
        }
        execution.independent_observation_evidence_emitted = true;
        execution.independent_observation_evidence = *observation;
    }

    if (request.mode != Core::GpuParticipationMode::GpuInLoop) {
        return execution;
    }

    if (!execution_adapter_) {
        execution.result = Core::contract_fail_closed(
            Core::ErrorCategory::DependencyUnavailable, "GPU_EXECUTION_ADAPTER_UNAVAILABLE",
            "gpu_in_loop requires a real CUDA or engine execution adapter; device nodes alone "
            "are insufficient",
            "execution_adapter");
        return execution;
    }
    const std::string expected_adapter_id = execution_adapter_->adapter_id();
    if (expected_adapter_id.empty()) {
        execution.result = Core::contract_fail_closed(
            Core::ErrorCategory::ContractViolation, "GPU_EXECUTION_ADAPTER_ID_INVALID",
            "gpu_in_loop execution adapters require a stable nonempty identity",
            "execution_adapter.adapter_id");
        return execution;
    }
    if (observation != nullptr && !observation_sink_) {
        execution.result = Core::contract_fail_closed(
            Core::ErrorCategory::DependencyUnavailable, "GPU_OBSERVATION_EVIDENCE_SINK_UNAVAILABLE",
            "real GPU network observations require an independent S8 evidence sink",
            "observation_sink");
        return execution;
    }
    if (request.task.communication_bytes > 0 && !communication_sink_) {
        execution.result = Core::contract_fail_closed(
            Core::ErrorCategory::DependencyUnavailable, "GPU_COMMUNICATION_DEMAND_SINK_UNAVAILABLE",
            "gpu_in_loop communication requires an S7/S5-to-S6 simulation demand sink",
            "communication_sink");
        return execution;
    }
    if (request.task.communication_bytes > 0) {
        Core::GpuCommunicationLoweringResult lowering =
            Core::lower_gpu_task_communication(request.task);
        if (!lowering.result.succeeded()) {
            execution.result = lowering.result;
            return execution;
        }
        execution.communication_demand_batch = std::move(lowering.batch);
        for (const auto &round : execution.communication_demand_batch.rounds) {
            execution.communication_demands.insert(execution.communication_demands.end(),
                                                   round.demands.begin(), round.demands.end());
        }
        const Core::ContractResult preflight_result =
            communication_sink_->preflight(execution.communication_demand_batch);
        if (!preflight_result.succeeded()) {
            execution.result = preflight_result;
            return execution;
        }
    }

    Core::GpuExecutionReceipt receipt;
    const Core::ContractResult adapter_result =
        execution_adapter_->execute(request.environment, request.task, receipt);
    if (!adapter_result.succeeded()) {
        execution.result = adapter_result;
        return execution;
    }
    return commit_completed_gpu_execution(request, observation, expected_adapter_id, receipt,
                                          communication_sink_, observation_sink_,
                                          std::move(execution));
}

} // namespace Device
} // namespace TileSim
