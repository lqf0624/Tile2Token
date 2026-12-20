#ifndef TILESIM_S1_RUNTIME_RUNTIME_STATE_MACHINE_H
#define TILESIM_S1_RUNTIME_RUNTIME_STATE_MACHINE_H

#include "Core/PlatformContracts.h"
#include "Core/RuntimeReplay.h"
#include "S1_Runtime/EngineSemanticProfile.h"

#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <set>
#include <memory>
#include <string>
#include <vector>

namespace TileSim {
namespace Runtime {

enum class RuntimeTriggerKind {
    RequestArrival,
    ModelExecutionCompleted,
    KvPressure,
    NetworkFeedback,
    Preempt,
    Recover,
    KvHandoffCompleted,
    KvOffloadCompleted,
    KvRestoreCompleted,
    SchedulerTick
};

enum class RuntimeRequestLifecycle {
    Queued,
    PrefillReady,
    PrefillRunning,
    HandoffWaiting,
    RestoreWaiting,
    DecodeReady,
    DecodeRunning,
    Preempted,
    Completed,
    Rejected
};

enum class ModelCallPhase { Prefill, Decode, Router, Mixed };
enum class MoeRoutingMode { NotApplicable, OfflineObserved, OnlineDeferred };

struct RuntimeRequestInput {
    std::string request_id;
    std::string model_id;
    uint64_t arrival_time_ps = 0;
    uint64_t prompt_tokens = 0;
    uint64_t decode_tokens = 0;
    uint64_t logical_kv_tokens = 0;
    uint64_t prefix_reuse_tokens = 0;
    int priority_class = 0;
    std::string placement_group_id;
    std::string disaggregation_group_id;
    std::string kv_handoff_id;
    MoeRoutingMode moe_routing_mode = MoeRoutingMode::NotApplicable;
    std::vector<uint64_t> observed_expert_assignments;
};

struct RuntimeMachineConfig {
    uint64_t max_active_requests = 1;
    uint64_t max_batch_size = 1;
    bool independent_execution_groups = false;
    uint64_t max_inflight_calls_per_group = 1;
    std::map<std::string,uint64_t> group_kv_capacity_tokens;
    uint64_t kv_capacity_tokens = std::numeric_limits<uint64_t>::max();
    uint64_t initial_kv_tokens = 0;
    double kv_admission_watermark = 1.0;
    uint64_t chunked_prefill_tokens = 0;
    uint64_t max_batch_tokens = 0;
    uint64_t incremental_block_tokens = 0;
    bool prefill_decode_separation = false;
    bool wait_for_kv_handoff = true;
    bool prefill_emits_first_token = false;
    Core::RuntimeReplayProgram replay;
    // Read-only availability probe for prefix-aware ordering; never acquires physical pages.
    std::function<uint64_t(const RuntimeRequestInput &, uint64_t)> probe_prefix;
    // Optional admission-time physical prefix acquisition; returns the acquired token count.
    // It runs only after the logical capacity and active-slot checks pass.
    std::function<uint64_t(const RuntimeRequestInput &, uint64_t)> acquire_prefix;
};

struct RuntimeTrigger {
    template<class A> void dense_archive(A &a) { a(kind,event_time_ps,arrivals,completed_call_id,discard_kv,defer_dispatch,defer_admission,pressure_active,target_request_ids,feedback_id,feedback_domain,pressure_until_time_ps); }
    RuntimeTrigger() = default;
    RuntimeTrigger(RuntimeTriggerKind trigger_kind, uint64_t time_ps,
                   std::vector<RuntimeRequestInput> new_arrivals, std::string completed_id,
                   bool pressure, std::vector<std::string> target_ids = {},
                   std::string feedback_id = {}, std::string feedback_domain = {},
                   uint64_t pressure_until_ps = 0);

    RuntimeTriggerKind kind = RuntimeTriggerKind::RequestArrival;
    uint64_t event_time_ps = 0;
    std::vector<RuntimeRequestInput> arrivals;
    std::string completed_call_id;
    bool discard_kv = false;
    bool defer_dispatch = false;
    bool defer_admission = false;
    bool pressure_active = false;
    std::vector<std::string> target_request_ids;
    // Resource feedback lineage.  Empty values preserve legacy trigger callers.
    std::string feedback_id;
    std::string feedback_domain;
    uint64_t pressure_until_time_ps = 0;
};

struct LogicalCacheIntent {
    std::string intent_id;
    std::string request_id;
    std::string intent_kind;
    uint64_t token_count = 0;
    std::string source_pool;
    std::string destination_pool;
};

struct ModelExecutionCall {
    std::string call_id;
    std::string batch_id;
    std::string iteration_id;
    bool recompute = false;
    ModelCallPhase phase = ModelCallPhase::Prefill;
    std::vector<std::string> request_ids;
    std::map<std::string, uint64_t> token_begin;
    std::map<std::string, uint64_t> token_end;
    MoeRoutingMode moe_routing_mode = MoeRoutingMode::NotApplicable;
    std::map<std::string, std::vector<uint64_t>> observed_expert_assignments;
    // Optional call-local observed facts. Empty preserves legacy request-wide tables.
    std::map<std::string, std::pair<uint64_t,uint64_t>> observed_route_token_windows;
    // Runtime-created calls retain immutable request-level storage, never the full table per call.
    std::map<std::string, std::shared_ptr<const std::vector<uint64_t>>> observed_routing_tables;
    const std::vector<uint64_t> &observed_assignments_for(const std::string &id) const {
        const auto shared = observed_routing_tables.find(id);
        if (shared != observed_routing_tables.end() && shared->second) return *shared->second;
        return observed_expert_assignments.at(id);
    }
    std::string execution_pool;
    // Required only when phase is Mixed. All other members are decoding.
    std::set<std::string> prefill_members;
    bool is_prefill(const std::string &request_id) const {
        return phase == ModelCallPhase::Prefill ||
               (phase == ModelCallPhase::Mixed && prefill_members.count(request_id));
    }
    bool is_decode(const std::string &request_id) const {
        return phase == ModelCallPhase::Decode ||
               (phase == ModelCallPhase::Mixed && !prefill_members.count(request_id));
    }
};

struct RuntimeDecision {
    TileSim::Core::ContractResult result;
    std::string decision_id;
    std::string trigger;
    std::vector<std::string> ordered_request_ids;
    // Incremental KV grows on dispatch, independently of the queued-to-ready transition.
    std::vector<std::string> incremental_admissions;
    std::vector<LogicalCacheIntent> cache_intents;
    std::vector<ModelExecutionCall> model_execution_calls;

    bool succeeded() const noexcept;
};

struct RuntimeRequestSnapshot {
    std::string request_id;
    RuntimeRequestLifecycle lifecycle = RuntimeRequestLifecycle::Queued;
    uint64_t processed_prefill_tokens = 0;
    uint64_t processed_decode_tokens = 0;
    std::string outstanding_call_id;
};

class RuntimeStateMachine {
  public:
    // Explicit data-only owner state; configuration is rebound by the verified Dense host.
    template<class A> void dense_archive(A &a) { a(requests_,replay_cursor_,decision_sequence_,batch_sequence_,iteration_sequence_,call_sequence_,network_pressure_sources_,kv_pressure_domains_,logical_kv_tokens_in_use_); }

    RuntimeStateMachine(EngineSemanticProfile profile, RuntimeMachineConfig config);
    void rebind_prefix_callbacks(decltype(RuntimeMachineConfig::acquire_prefix) acquire,
                                decltype(RuntimeMachineConfig::probe_prefix) probe) {
        config_.acquire_prefix=std::move(acquire);config_.probe_prefix=std::move(probe);
    }

    RuntimeDecision advance(const RuntimeTrigger &trigger) noexcept;
    std::vector<RuntimeRequestSnapshot> snapshot() const;
    std::string boundary_state_json() const;
    // Pure ordered selection; physical release and recovery are committed by the DES host.
    std::vector<std::string> pressure_victims(uint64_t event_time_ps) const;
    bool replay_complete() const {
        return !config_.replay.enabled() || replay_cursor_ == config_.replay.calls.size();
    }

  private:
    struct RequestState {
        RuntimeRequestInput input;
        RuntimeRequestLifecycle lifecycle = RuntimeRequestLifecycle::Queued;
        uint64_t processed_prefill_tokens = 0;
        uint64_t processed_decode_tokens = 0;
        uint64_t scheduled_token_end = 0;
        uint64_t enqueue_order = 0;
        std::string outstanding_call_id;
        bool logical_kv_reserved = false;
        bool needs_recompute = false;
        bool kv_offloaded = false;
        bool offload_eligible = false;
        std::shared_ptr<const std::vector<uint64_t>> observed_routing_table;
    };

    EngineSemanticProfile profile_;
    RuntimeMachineConfig config_;
    std::map<std::string, RequestState> requests_;
    size_t replay_cursor_ = 0;
    uint64_t decision_sequence_ = 0;
    uint64_t batch_sequence_ = 0;
    uint64_t iteration_sequence_ = 0;
    uint64_t call_sequence_ = 0;
    // Network pressure is scoped to a request, placement/domain, or the
    // empty global scope.  This avoids delaying unrelated prefill work.
    // Each scope retains independent pressure sources so overlapping network
    // demands cannot clear one another prematurely.
    std::map<std::string, std::map<std::string, uint64_t>> network_pressure_sources_;
    std::set<std::string> kv_pressure_domains_;
    uint64_t logical_kv_tokens_in_use_ = 0;
};

std::string to_string(RuntimeTriggerKind kind);
std::string to_string(RuntimeRequestLifecycle lifecycle);
std::string to_string(ModelCallPhase phase);
std::string to_string(MoeRoutingMode mode);

} // namespace Runtime
} // namespace TileSim

#endif // TILESIM_S1_RUNTIME_RUNTIME_STATE_MACHINE_H
