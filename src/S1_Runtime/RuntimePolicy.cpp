#include "S1_Runtime/RuntimePolicy.h"

#include <algorithm>
#include <cmath>

namespace TileSim {
namespace Runtime {

namespace {

size_t requested_reservation_tokens(const RuntimeRequestState& request) {
    if (request.phase != RequestPhase::Decode) {
        return request.kv_tokens;
    }

    const size_t future_decode_tokens =
        request.remaining_decode_tokens == 0 ? request.decode_tokens : request.remaining_decode_tokens;
    return request.kv_tokens + future_decode_tokens;
}

size_t watermark_capacity_tokens(const RuntimePolicyState& policy_state) {
    if (policy_state.kv_state.config.capacity_tokens == 0 ||
        policy_state.kv_admission_watermark <= 0.0 ||
        policy_state.kv_admission_watermark >= 1.0) {
        return 0;
    }

    return static_cast<size_t>(
        std::floor(static_cast<double>(policy_state.kv_state.config.capacity_tokens) *
                   policy_state.kv_admission_watermark));
}

bool fabric_backpressure_throttle_active(const RuntimePolicyState& policy_state) {
    return policy_state.fabric_backpressure_active &&
           policy_state.fabric_backpressure_throttle_threshold_us > 0.0 &&
           policy_state.fabric_backpressure_delay_us >=
               policy_state.fabric_backpressure_throttle_threshold_us;
}

} // namespace

std::string to_string(RequestPhase phase) {
    return phase == RequestPhase::Decode ? "decode" : "prefill";
}

RuntimeQueueSnapshot RuntimePolicyAnalyzer::summarize(
    const std::vector<RuntimeRequestState>& pending_requests,
    const std::vector<RuntimeRequestState>& active_requests,
    const RuntimePolicyState& policy_state,
    uint64_t current_time_ps) const {
    RuntimeQueueSnapshot snapshot;
    for (const auto& request : pending_requests) {
        if (request.phase == RequestPhase::Decode) {
            ++snapshot.pending_decode_count;
        } else {
            ++snapshot.pending_prefill_count;
        }
        if (current_time_ps >= request.arrival_time_ps) {
            snapshot.oldest_pending_wait_ps = std::max(
                snapshot.oldest_pending_wait_ps,
                current_time_ps - request.arrival_time_ps);
        }
    }
    for (const auto& request : active_requests) {
        if (request.phase == RequestPhase::Decode) {
            ++snapshot.active_decode_count;
        } else {
            ++snapshot.active_prefill_count;
        }
    }
    const size_t capacity = policy_state.kv_state.config.capacity_tokens;
    if (capacity > 0) {
        const size_t pressure_tokens = std::max(
            policy_state.kv_state.used_tokens,
            policy_state.kv_state.reserved_tokens);
        snapshot.kv_pressure_ratio = static_cast<double>(pressure_tokens) / static_cast<double>(capacity);
    }

    if (fabric_backpressure_throttle_active(policy_state) &&
        snapshot.pending_prefill_count > 0) {
        snapshot.recommended_action = "throttle_prefill_for_fabric_backpressure";
    } else if (snapshot.kv_pressure_ratio >= policy_state.kv_admission_watermark &&
        policy_state.kv_admission_watermark > 0.0) {
        snapshot.recommended_action = "apply_kv_backpressure";
    } else if (snapshot.pending_decode_count > 0) {
        snapshot.recommended_action = "serve_decode";
    } else if (snapshot.pending_prefill_count > 0) {
        snapshot.recommended_action = "serve_prefill";
    }
    return snapshot;
}

AdmissionDecision BasicAdmissionController::evaluate(const RuntimeRequestState& request,
                                                     const RuntimePolicyState& policy_state) const {
    RuntimePolicyState mutable_state = policy_state;
    AdmissionDecision decision;

    if (policy_state.active_requests >= policy_state.max_active_requests) {
        decision.reason = "active_request_limit";
        return decision;
    }

    Memory::KVAllocator allocator;
    const size_t reserved_tokens = requested_reservation_tokens(request);
    const size_t watermark_capacity = watermark_capacity_tokens(policy_state);
    const size_t projected_pressure_tokens = std::max(
        policy_state.kv_state.used_tokens + request.kv_tokens,
        policy_state.kv_state.reserved_tokens + reserved_tokens);
    if (watermark_capacity > 0 && projected_pressure_tokens > watermark_capacity) {
        decision.reason = "kv_pressure_admission_limit";
        return decision;
    }

    const auto allocation = allocator.try_allocate(
        mutable_state.kv_state, request.request_id, request.kv_tokens, reserved_tokens);
    if (!allocation.allocated) {
        decision.reason = allocation.reason;
        return decision;
    }

    decision.admitted = true;
    decision.reason = "admitted";
    decision.charged_kv_tokens = allocation.charged_tokens;
    decision.reserved_kv_tokens = allocation.reserved_tokens;
    return decision;
}

BatchPlan FifoBatchPlanner::build_plan(const std::vector<RuntimeRequestState>& pending_requests,
                                     size_t max_batch_size) const {
    BatchPlan plan;
    if (pending_requests.empty() || max_batch_size == 0) {
        return plan;
    }

    std::vector<RuntimeRequestState> ordered = pending_requests;
    std::stable_sort(ordered.begin(), ordered.end(),
                     [](const RuntimeRequestState& lhs, const RuntimeRequestState& rhs) {
                         return lhs.arrival_time_ps < rhs.arrival_time_ps;
                     });

    plan.batch_id = "runtime_batch_0";
    plan.phase = ordered.front().phase;

    for (const auto& request : ordered) {
        if (plan.request_ids.size() >= max_batch_size) {
            break;
        }
        if (request.phase != plan.phase) {
            continue;
        }
        plan.request_ids.push_back(request.request_id);
        plan.reserved_kv_tokens += request.kv_tokens;
    }

    return plan;
}

BatchPlan DecodePriorityBatchPlanner::build_plan(const std::vector<RuntimeRequestState>& pending_requests,
                                                 size_t max_batch_size) const {
    BatchPlan plan;
    if (pending_requests.empty() || max_batch_size == 0) {
        return plan;
    }

    std::vector<RuntimeRequestState> ordered = pending_requests;
    std::stable_sort(ordered.begin(), ordered.end(),
                     [](const RuntimeRequestState& lhs, const RuntimeRequestState& rhs) {
                         if (lhs.phase != rhs.phase) {
                             return lhs.phase == RequestPhase::Decode;
                         }
                         if (lhs.priority_class != rhs.priority_class) {
                             return lhs.priority_class > rhs.priority_class;
                         }
                         return lhs.arrival_time_ps < rhs.arrival_time_ps;
                     });

    plan.batch_id = "runtime_batch_0";
    plan.phase = ordered.front().phase;

    for (const auto& request : ordered) {
        if (plan.request_ids.size() >= max_batch_size) {
            break;
        }
        if (request.phase != plan.phase) {
            continue;
        }
        plan.request_ids.push_back(request.request_id);
        plan.reserved_kv_tokens += request.kv_tokens;
    }

    return plan;
}

BatchPlan StarvationAwareBatchPlanner::build_plan(
    const std::vector<RuntimeRequestState>& pending_requests,
    size_t max_batch_size,
    uint64_t current_time_ps,
    uint64_t prefill_starvation_threshold_ps) const {
    if (pending_requests.empty() || max_batch_size == 0) {
        return {};
    }

    bool has_starved_prefill = false;
    for (const auto& request : pending_requests) {
        if (request.phase != RequestPhase::Prefill || current_time_ps < request.arrival_time_ps) {
            continue;
        }
        if (current_time_ps - request.arrival_time_ps >= prefill_starvation_threshold_ps) {
            has_starved_prefill = true;
            break;
        }
    }

    if (!has_starved_prefill) {
        DecodePriorityBatchPlanner decode_priority;
        return decode_priority.build_plan(pending_requests, max_batch_size);
    }

    std::vector<RuntimeRequestState> prefill_requests;
    for (const auto& request : pending_requests) {
        if (request.phase == RequestPhase::Prefill) {
            prefill_requests.push_back(request);
        }
    }
    FifoBatchPlanner fifo;
    return fifo.build_plan(prefill_requests, max_batch_size);
}

BatchPlan FabricBackpressureAwareBatchPlanner::build_plan(
    const std::vector<RuntimeRequestState>& pending_requests,
    size_t max_batch_size,
    const RuntimePolicyState& policy_state) const {
    if (pending_requests.empty() || max_batch_size == 0) {
        return {};
    }

    if (!fabric_backpressure_throttle_active(policy_state)) {
        DecodePriorityBatchPlanner decode_priority;
        return decode_priority.build_plan(pending_requests, max_batch_size);
    }

    std::vector<RuntimeRequestState> decode_requests;
    for (const auto& request : pending_requests) {
        if (request.phase == RequestPhase::Decode) {
            decode_requests.push_back(request);
        }
    }
    if (!decode_requests.empty()) {
        DecodePriorityBatchPlanner decode_priority;
        return decode_priority.build_plan(decode_requests, max_batch_size);
    }

    const size_t prefill_limit = std::max<size_t>(
        1,
        std::min(max_batch_size, policy_state.fabric_backpressure_prefill_batch_limit));
    std::vector<RuntimeRequestState> prefill_requests;
    for (const auto& request : pending_requests) {
        if (request.phase == RequestPhase::Prefill) {
            prefill_requests.push_back(request);
        }
    }
    FifoBatchPlanner fifo;
    return fifo.build_plan(prefill_requests, prefill_limit);
}

} // namespace Runtime
} // namespace TileSim
