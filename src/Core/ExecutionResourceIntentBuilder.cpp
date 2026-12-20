#include "Core/ExecutionResourceIntentBuilder.h"

#include <cmath>

namespace TileSim {
namespace Core {

ExecutionResourceIntentBuildResult ExecutionResourceIntentBuilder::build(
    const TileSim::Execution::ExecutionFragment &fragment,
    const ExecutionResourceDescriptor &descriptor) const noexcept {
    ExecutionResourceIntentBuildResult output;
    if (fragment.fragment_id.empty() || fragment.request_id.empty() ||
        fragment.model_execution_call_id.empty() ||
        descriptor.expected_fragment_count_for_call == 0) {
        output.result = contract_fail_closed(
            ErrorCategory::InvalidInput, "RESOURCE_DESCRIPTOR_IDENTITY_INVALID",
            "execution resource conversion requires fragment identity and expected count",
            fragment.fragment_id);
        return output;
    }
    if (!std::isfinite(descriptor.device_flop_count) || descriptor.device_flop_count < 0.0) {
        output.result = contract_fail_closed(
            ErrorCategory::InvalidInput, "RESOURCE_DEVICE_FLOP_INVALID",
            "device FLOP demand must be finite and non-negative", fragment.fragment_id);
        return output;
    }
    const bool has_kv_operation =
        descriptor.kv_bytes > 0 ||
        descriptor.kv_operation_kind == TileSim::Memory::KVOperationKind::Release;
    if (descriptor.device_flop_count <= 0.0 && descriptor.device_memory_bytes == 0 &&
        !has_kv_operation && descriptor.communication_bytes == 0) {
        output.result = contract_fail_closed(
            ErrorCategory::InvalidInput, "RESOURCE_DESCRIPTOR_EMPTY",
            "execution resource descriptor contains no resource demand", fragment.fragment_id);
        return output;
    }
    if (descriptor.parallel_kind == ParallelResourceKind::Local &&
        descriptor.communication_bytes > 0) {
        output.result = contract_fail_closed(
            ErrorCategory::InvalidInput, "RESOURCE_LOCAL_DESCRIPTOR_INVALID",
            "local execution cannot express a communication resource demand", fragment.fragment_id);
        return output;
    }

    output.intent.fragment = fragment;
    output.intent.event_time_ps = descriptor.event_time_ps;
    output.intent.expected_fragment_count_for_call = descriptor.expected_fragment_count_for_call;

    if (descriptor.device_flop_count > 0.0 || descriptor.device_memory_bytes > 0) {
        TileSim::S4::DeviceResourceTask task;
        task.task_id = fragment.fragment_id + "_device";
        task.request_id = fragment.request_id;
        task.fragment_id = fragment.fragment_id;
        task.model_execution_call_id = fragment.model_execution_call_id;
        task.kind =
            descriptor.device_flop_count > 0.0 && descriptor.device_memory_bytes > 0
                ? TileSim::S4::DeviceTaskKind::ComputeAndMemory
                : (descriptor.device_flop_count > 0.0 ? TileSim::S4::DeviceTaskKind::Compute
                                                      : TileSim::S4::DeviceTaskKind::Memory);
        task.operation_kind = fragment.operation_kind;
        task.shape = descriptor.device_shape;
        task.flop_count = descriptor.device_flop_count;
        task.memory_bytes = descriptor.device_memory_bytes;
        task.stream_id = descriptor.device_stream_id;
        task.ready_time_ps = descriptor.event_time_ps;
        output.intent.device_task = std::move(task);
    }

    if (has_kv_operation) {
        TileSim::Memory::KVCacheOperation operation;
        operation.operation_id = fragment.fragment_id + "_kv";
        operation.request_id = fragment.request_id;
        operation.fragment_id = fragment.fragment_id;
        operation.model_execution_call_id = fragment.model_execution_call_id;
        operation.kind = descriptor.kv_operation_kind;
        operation.content_key = descriptor.kv_content_key;
        operation.bytes = descriptor.kv_bytes;
        operation.source_pool = descriptor.source_pool;
        operation.destination_pool = descriptor.destination_pool;
        operation.allow_prefix_reuse = !descriptor.kv_content_key.empty();
        operation.event_time_ps = descriptor.event_time_ps;
        output.intent.kv_operation = std::move(operation);
    }

    if (descriptor.parallel_kind != ParallelResourceKind::Local) {
        constexpr size_t required_participants = 2;
        if (descriptor.participants.size() < required_participants ||
            descriptor.communication_bytes == 0) {
            output.result = contract_fail_closed(
                ErrorCategory::InvalidInput, "RESOURCE_PARALLEL_DESCRIPTOR_INVALID",
                "parallel execution requires participants and communication bytes",
                fragment.fragment_id);
            return output;
        }
        if (descriptor.parallel_kind == ParallelResourceKind::PipelineParallel &&
            descriptor.participants.size() != 2) {
            output.result = contract_fail_closed(
                ErrorCategory::InvalidInput, "RESOURCE_PP_PARTICIPANTS_INVALID",
                "pipeline-parallel transfer requires exactly two adjacent stage endpoints",
                fragment.fragment_id);
            return output;
        }
        TileSim::Collective::CollectiveOperation operation;
        operation.collective_id = fragment.fragment_id + "_communication";
        operation.request_id = fragment.request_id;
        operation.fragment_id = fragment.fragment_id;
        operation.model_execution_call_id = fragment.model_execution_call_id;
        operation.participants = descriptor.participants;
        operation.participant_groups = descriptor.participant_groups;
        operation.message_bytes = descriptor.communication_bytes;
        operation.chunk_bytes = descriptor.communication_chunk_bytes;
        operation.ready_time_ps = descriptor.event_time_ps;
        switch (descriptor.parallel_kind) {
        case ParallelResourceKind::TensorParallel:
            switch (descriptor.tensor_collective) {
            case ExecutionResourceDescriptor::TensorCollective::AllReduce:
                operation.collective_type = "allreduce";
                break;
            case ExecutionResourceDescriptor::TensorCollective::ReduceScatter:
                operation.collective_type = "reducescatter";
                break;
            case ExecutionResourceDescriptor::TensorCollective::AllGather:
                operation.collective_type = "allgather";
                break;
            }
            operation.algorithm = TileSim::Collective::CollectiveAlgorithm::Ring;
            break;
        case ParallelResourceKind::PipelineParallel:
            operation.collective_type = "sendrecv";
            operation.algorithm = TileSim::Collective::CollectiveAlgorithm::Ring;
            break;
        case ParallelResourceKind::ExpertParallel:
        case ParallelResourceKind::MoeExpert:
            operation.collective_type = "alltoall";
            operation.algorithm = descriptor.participant_groups.empty()
                                      ? TileSim::Collective::CollectiveAlgorithm::Ring
                                      : TileSim::Collective::CollectiveAlgorithm::Hierarchical;
            break;
        case ParallelResourceKind::Local:
            break;
        }
        output.intent.collective_operation = std::move(operation);
    }
    output.result = contract_success();
    return output;
}

std::string to_string(const ParallelResourceKind kind) {
    switch (kind) {
    case ParallelResourceKind::Local:
        return "local";
    case ParallelResourceKind::TensorParallel:
        return "tensor_parallel";
    case ParallelResourceKind::PipelineParallel:
        return "pipeline_parallel";
    case ParallelResourceKind::ExpertParallel:
        return "expert_parallel";
    case ParallelResourceKind::MoeExpert:
        return "moe_expert";
    }
    return "unknown";
}

} // namespace Core
} // namespace TileSim
