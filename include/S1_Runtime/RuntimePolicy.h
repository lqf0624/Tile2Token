#ifndef TILESIM_S1_RUNTIME_RUNTIME_POLICY_H
#define TILESIM_S1_RUNTIME_RUNTIME_POLICY_H

#include "S3_Memory/KVMemory.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace TileSim {
namespace Runtime {

enum class RequestPhase {
    Prefill,
    Decode
};

struct RuntimeRequestState {
    std::string request_id;
    uint64_t arrival_time_ps = 0;
    size_t prompt_tokens = 0;
    size_t decode_tokens = 0;
    size_t remaining_decode_tokens = 0;
    size_t kv_tokens = 0;
    size_t charged_kv_tokens = 0;
    size_t reserved_kv_tokens = 0;
    int priority_class = 0;
    RequestPhase phase = RequestPhase::Prefill;
};

struct RuntimePolicyState {
    size_t max_active_requests = 0;
    size_t active_requests = 0;
    double kv_admission_watermark = 1.0;
    bool fabric_backpressure_active = false;
    double fabric_backpressure_delay_us = 0.0;
    double fabric_backpressure_throttle_threshold_us = 0.0;
    size_t fabric_backpressure_prefill_batch_limit = 1;
    Memory::KVState kv_state;
};

struct AdmissionDecision {
    bool admitted = false;
    std::string reason;
    size_t charged_kv_tokens = 0;
    size_t reserved_kv_tokens = 0;
};

struct BatchPlan {
    std::string batch_id;
    RequestPhase phase = RequestPhase::Prefill;
    std::vector<std::string> request_ids;
    size_t reserved_kv_tokens = 0;
};

struct RuntimeQueueSnapshot {
    size_t pending_prefill_count = 0;
    size_t pending_decode_count = 0;
    size_t active_prefill_count = 0;
    size_t active_decode_count = 0;
    uint64_t oldest_pending_wait_ps = 0;
    double kv_pressure_ratio = 0.0;
    std::string recommended_action = "idle";
};

class RuntimePolicyAnalyzer {
public:
    RuntimeQueueSnapshot summarize(const std::vector<RuntimeRequestState>& pending_requests,
                                   const std::vector<RuntimeRequestState>& active_requests,
                                   const RuntimePolicyState& policy_state,
                                   uint64_t current_time_ps) const;
};

class BasicAdmissionController {
public:
    AdmissionDecision evaluate(const RuntimeRequestState& request,
                               const RuntimePolicyState& policy_state) const;
};

class FifoBatchPlanner {
public:
    BatchPlan build_plan(const std::vector<RuntimeRequestState>& pending_requests,
                         size_t max_batch_size) const;
};

class DecodePriorityBatchPlanner {
public:
    BatchPlan build_plan(const std::vector<RuntimeRequestState>& pending_requests,
                         size_t max_batch_size) const;
};

class StarvationAwareBatchPlanner {
public:
    BatchPlan build_plan(const std::vector<RuntimeRequestState>& pending_requests,
                         size_t max_batch_size,
                         uint64_t current_time_ps,
                         uint64_t prefill_starvation_threshold_ps) const;
};

class FabricBackpressureAwareBatchPlanner {
public:
    BatchPlan build_plan(const std::vector<RuntimeRequestState>& pending_requests,
                         size_t max_batch_size,
                         const RuntimePolicyState& policy_state) const;
};

std::string to_string(RequestPhase phase);

} // namespace Runtime
} // namespace TileSim

#endif // TILESIM_S1_RUNTIME_RUNTIME_POLICY_H
