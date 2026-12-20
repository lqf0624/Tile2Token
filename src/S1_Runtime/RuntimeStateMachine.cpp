#include "Core/TextSupport.h"
#include <sstream>
#include "S1_Runtime/RuntimeStateMachine.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <set>
#include <stdexcept>
#include <utility>

namespace TileSim {
namespace Runtime {

namespace {

bool is_ready(const RuntimeRequestLifecycle lifecycle) {
    return lifecycle == RuntimeRequestLifecycle::PrefillReady ||
           lifecycle == RuntimeRequestLifecycle::DecodeReady;
}

bool is_active(const RuntimeRequestLifecycle lifecycle) {
    return lifecycle == RuntimeRequestLifecycle::PrefillReady ||
           lifecycle == RuntimeRequestLifecycle::PrefillRunning ||
           lifecycle == RuntimeRequestLifecycle::DecodeReady ||
           lifecycle == RuntimeRequestLifecycle::DecodeRunning ||
           lifecycle == RuntimeRequestLifecycle::HandoffWaiting ||
           lifecycle == RuntimeRequestLifecycle::RestoreWaiting;
}

uint64_t admission_limit_tokens(const RuntimeMachineConfig &config) {
    if (config.kv_admission_watermark >= 1.0) {
        return config.kv_capacity_tokens;
    }
    return static_cast<uint64_t>(
        std::floor(static_cast<long double>(config.kv_capacity_tokens) *
                   static_cast<long double>(config.kv_admission_watermark)));
}

} // namespace

RuntimeStateMachine::RuntimeStateMachine(EngineSemanticProfile profile, RuntimeMachineConfig config)
    : profile_(std::move(profile)), config_(std::move(config)),
      logical_kv_tokens_in_use_(config_.initial_kv_tokens) {
    Core::validate_runtime_replay(config_.replay);
}

RuntimeTrigger::RuntimeTrigger(RuntimeTriggerKind trigger_kind, const uint64_t time_ps,
                               std::vector<RuntimeRequestInput> new_arrivals,
                               std::string completed_id, const bool pressure,
                               std::vector<std::string> target_ids,
                               std::string feedback_identity, std::string feedback_scope,
                               const uint64_t pressure_until_ps)
    : kind(trigger_kind), event_time_ps(time_ps), arrivals(std::move(new_arrivals)),
      completed_call_id(std::move(completed_id)), pressure_active(pressure),
      target_request_ids(std::move(target_ids)), feedback_id(std::move(feedback_identity)),
      feedback_domain(std::move(feedback_scope)), pressure_until_time_ps(pressure_until_ps) {}

bool RuntimeDecision::succeeded() const noexcept {
    return result.succeeded();
}

std::vector<std::string> RuntimeStateMachine::pressure_victims(uint64_t now) const {
    const auto limit = admission_limit_tokens(config_);
    if (logical_kv_tokens_in_use_ > limit)
        return {};
    std::vector<const RequestState *> waiting, victims;
    uint64_t active = 0;
    for (const auto &[id, state] : requests_) {
        (void)id;
        if (is_active(state.lifecycle))
            ++active;
        if (state.lifecycle == RuntimeRequestLifecycle::Queued && !state.logical_kv_reserved &&
            state.input.arrival_time_ps <= now && state.input.logical_kv_tokens <= limit)
            waiting.push_back(&state);
        if (state.lifecycle == RuntimeRequestLifecycle::DecodeReady && state.logical_kv_reserved &&
            state.processed_decode_tokens && state.outstanding_call_id.empty())
            victims.push_back(&state);
    }
    std::sort(waiting.begin(), waiting.end(), [](const auto *a, const auto *b) {
        if (a->input.priority_class != b->input.priority_class)
            return a->input.priority_class > b->input.priority_class;
        if (a->input.arrival_time_ps != b->input.arrival_time_ps)
            return a->input.arrival_time_ps < b->input.arrival_time_ps;
        return a->input.request_id < b->input.request_id;
    });
    std::sort(victims.begin(), victims.end(), [](const auto *a, const auto *b) {
        if (a->input.priority_class != b->input.priority_class)
            return a->input.priority_class < b->input.priority_class;
        if (a->input.logical_kv_tokens != b->input.logical_kv_tokens)
            return a->input.logical_kv_tokens > b->input.logical_kv_tokens;
        return a->input.request_id < b->input.request_id;
    });
    if (waiting.empty())
        return {};
    const auto &candidate = *waiting.front();
    uint64_t free = limit - logical_kv_tokens_in_use_;
    if (candidate.input.logical_kv_tokens <= free)
        return {}; // No KV pressure.
    std::vector<std::string> selected;
    for (const auto *victim : victims) {
        if (victim->input.priority_class >= candidate.input.priority_class)
            break;
        selected.push_back(victim->input.request_id);
        free += victim->input.logical_kv_tokens;
        --active;
        if (free >= candidate.input.logical_kv_tokens && active < config_.max_active_requests)
            return selected;
    }
    return {}; // Never discard work if the selected request still cannot be admitted.
}

RuntimeDecision RuntimeStateMachine::advance(const RuntimeTrigger &trigger) noexcept {
    RuntimeDecision decision;
    decision.decision_id = "decision_" + std::to_string(decision_sequence_++);
    decision.trigger = to_string(trigger.kind);

    const bool token_budget = uses_iteration_token_budget(profile_.scheduler_kind);
    const bool running_first = profile_.scheduler_kind == EngineSchedulerKind::RunningFirstFcfs;
    const bool mixed_batch = running_first || profile_.scheduler_kind == EngineSchedulerKind::JointDecodePrefill;
    const bool prefill_first = profile_.scheduler_kind == EngineSchedulerKind::PrefillFirst;
    const bool parallel_budget = mixed_batch &&
        std::find(profile_.supported_features.begin(), profile_.supported_features.end(),
                  "composed_parallel") != profile_.supported_features.end();
    const auto block = config_.incremental_block_tokens;
    if ((block && (!token_budget || config_.independent_execution_groups ||
                   config_.acquire_prefix || config_.probe_prefix)) ||
        (prefill_first && config_.chunked_prefill_tokens) ||
        token_budget != (config_.max_batch_tokens != 0) ||
        (token_budget && (config_.replay.enabled() || config_.prefill_decode_separation ||
                          (!parallel_budget && (config_.independent_execution_groups ||
                                                config_.max_inflight_calls_per_group != 1)) ||
                          !config_.prefill_emits_first_token ||
                          trigger.kind == RuntimeTriggerKind::Preempt ||
                          trigger.kind == RuntimeTriggerKind::Recover))) {
        decision.result = Core::contract_fail_closed(
            Core::ErrorCategory::UnsupportedFeature, "RUNTIME_ITERATION_BUDGET_SCOPE",
            "a token-budget profile requires a positive budget and joined dynamic execution");
        return decision;
    }
    if (running_first && (config_.max_active_requests != config_.max_batch_size ||
                          config_.probe_prefix || config_.acquire_prefix)) {
        decision.result = Core::contract_fail_closed(
            Core::ErrorCategory::UnsupportedFeature, "RUNTIME_RUNNING_FIRST_SCOPE",
            "running-first FCFS requires one shared request limit and uncached admission");
        return decision;
    }
    if (config_.max_active_requests == 0 || config_.max_batch_size == 0) {
        decision.result = TileSim::Core::contract_fail_closed(
            TileSim::Core::ErrorCategory::InvalidInput, "RUNTIME_CONFIG_LIMIT_ZERO",
            "runtime active-request and batch limits must be positive");
        return decision;
    }
    if (config_.kv_capacity_tokens == 0 || !std::isfinite(config_.kv_admission_watermark) ||
        config_.kv_admission_watermark <= 0.0 || config_.kv_admission_watermark > 1.0) {
        decision.result = TileSim::Core::contract_fail_closed(
            TileSim::Core::ErrorCategory::InvalidInput, "RUNTIME_CONFIG_KV_INVALID",
            "runtime logical KV capacity, initial occupancy, and admission watermark are invalid");
        return decision;
    }
    if (config_.independent_execution_groups &&
        (!config_.max_inflight_calls_per_group || config_.max_inflight_calls_per_group>64 ||
         config_.group_kv_capacity_tokens.empty() ||
         std::any_of(config_.group_kv_capacity_tokens.begin(),config_.group_kv_capacity_tokens.end(),
                     [](const auto& item){return item.first.empty() || !item.second;}))) {
        decision.result=TileSim::Core::contract_fail_closed(TileSim::Core::ErrorCategory::InvalidInput,
            "RUNTIME_PARALLEL_CONFIG_INVALID","independent groups require nonempty capacities and a bounded positive call window");
        return decision;
    }
    const uint64_t kv_admission_limit = admission_limit_tokens(config_);
    if (config_.initial_kv_tokens > kv_admission_limit) {
        decision.result = TileSim::Core::contract_fail_closed(
            TileSim::Core::ErrorCategory::InvalidInput, "RUNTIME_CONFIG_KV_INVALID",
            "runtime initial logical KV occupancy exceeds the admission limit");
        return decision;
    }

    if (trigger.kind == RuntimeTriggerKind::RequestArrival) {
        std::set<std::string> arrival_request_ids;
        for (const RuntimeRequestInput &arrival : trigger.arrivals) {
            const auto &reference = requests_.empty() ? trigger.arrivals.front() : requests_.begin()->second.input;
            if (running_first && (arrival.arrival_time_ps > trigger.event_time_ps ||
                                  arrival.priority_class || arrival.prefix_reuse_tokens ||
                                  arrival.model_id != reference.model_id ||
                                  arrival.placement_group_id != reference.placement_group_id ||
                                  arrival.disaggregation_group_id != reference.disaggregation_group_id ||
                                  arrival.kv_handoff_id != reference.kv_handoff_id ||
                                  arrival.moe_routing_mode != reference.moe_routing_mode)) {
                decision.result = Core::contract_fail_closed(
                    Core::ErrorCategory::UnsupportedFeature, "RUNTIME_RUNNING_FIRST_SCOPE",
                    "FCFS requires enqueued requests with a homogeneous model and routing policy",
                    arrival.request_id);
                return decision;
            }
            if (prefill_first && arrival.prompt_tokens > config_.max_batch_tokens) {
                decision.result = Core::contract_fail_closed(
                    Core::ErrorCategory::InvalidInput, "RUNTIME_UNCHUNKED_PROMPT_EXCEEDS_BUDGET",
                    "unchunked prefill must fit within one iteration", arrival.request_id);
                return decision;
            }
            if (config_.independent_execution_groups &&
                !config_.group_kv_capacity_tokens.count(arrival.placement_group_id)) {
                decision.result=TileSim::Core::contract_fail_closed(TileSim::Core::ErrorCategory::InvalidInput,
                    "RUNTIME_PARALLEL_GROUP_UNKNOWN","arrival must name a configured replica",arrival.request_id);
                return decision;
            }
            if (arrival.request_id.empty() || arrival.model_id.empty() ||
                arrival.prompt_tokens == 0 || arrival.logical_kv_tokens == 0 ||
                arrival.prefix_reuse_tokens > arrival.prompt_tokens ||
                (config_.prefill_decode_separation && config_.wait_for_kv_handoff &&
                 !config_.independent_execution_groups && arrival.prefix_reuse_tokens)) {
                decision.result = TileSim::Core::contract_fail_closed(
                    TileSim::Core::ErrorCategory::InvalidInput, "RUNTIME_REQUEST_INVALID",
                    "request identity, positive prompt and logical KV tokens, and a bounded reused "
                    "prefix are required",
                    arrival.request_id);
                return decision;
            }
            if (requests_.find(arrival.request_id) != requests_.end() ||
                !arrival_request_ids.insert(arrival.request_id).second) {
                decision.result = TileSim::Core::contract_fail_closed(
                    TileSim::Core::ErrorCategory::ContractViolation, "RUNTIME_REQUEST_DUPLICATED",
                    "request id must be unique", arrival.request_id);
                return decision;
            }
            if (arrival.moe_routing_mode == MoeRoutingMode::OfflineObserved &&
                arrival.observed_expert_assignments.empty()) {
                decision.result = TileSim::Core::contract_fail_closed(
                    TileSim::Core::ErrorCategory::InvalidInput,
                    "RUNTIME_OFFLINE_MOE_ASSIGNMENT_MISSING",
                    "offline MoE routing requires observed expert assignments", arrival.request_id);
                return decision;
            }
        }
        for (const RuntimeRequestInput &arrival : trigger.arrivals) {
            RequestState state;
            state.input = arrival;
            if (block) state.input.logical_kv_tokens = 0; // Charge only issued work.
            if (running_first)
                state.enqueue_order = requests_.size();
            state.processed_prefill_tokens = arrival.prefix_reuse_tokens;
            if (arrival.moe_routing_mode == MoeRoutingMode::OfflineObserved)
                state.observed_routing_table = std::make_shared<const std::vector<uint64_t>>(
                    std::move(state.input.observed_expert_assignments));
            requests_.emplace(arrival.request_id, std::move(state));
        }
    }

    // Only an already-ready Decode has waited through the just-finished
    // Prefill. A first token produced by that call has not waited yet.
    const bool fair = profile_.semantic_version == "vllm.0.6.tilesim_fair.v1";
    bool completed_prefill = false, decode_waited = false;
    if (trigger.kind == RuntimeTriggerKind::ModelExecutionCompleted) {
        bool found = false;
        for (auto &[request_id, state] : requests_) {
            (void)request_id;
            if (fair && state.lifecycle == RuntimeRequestLifecycle::DecodeReady)
                decode_waited = true;
            if (state.outstanding_call_id != trigger.completed_call_id) {
                continue;
            }
            found = true;
            state.outstanding_call_id.clear();
            if (state.needs_recompute) {
                if (block && state.scheduled_token_end <
                        state.input.prompt_tokens + state.processed_decode_tokens - 1) {
                    state.processed_prefill_tokens = state.scheduled_token_end;
                    state.scheduled_token_end = 0;
                    state.lifecycle = RuntimeRequestLifecycle::PrefillReady;
                    continue;
                }
                state.processed_prefill_tokens = state.input.prompt_tokens;
                state.needs_recompute = false;
                state.scheduled_token_end = 0;
                state.lifecycle = RuntimeRequestLifecycle::DecodeReady;
            } else if (state.lifecycle == RuntimeRequestLifecycle::PrefillRunning) {
                completed_prefill = true;
                state.processed_prefill_tokens = state.scheduled_token_end;
                state.scheduled_token_end = 0;
                if (state.processed_prefill_tokens >= state.input.prompt_tokens) {
                    if (config_.prefill_emits_first_token && state.input.decode_tokens > 0) {
                        state.processed_decode_tokens = 1;
                    }
                    if (state.processed_decode_tokens >= state.input.decode_tokens) {
                        state.lifecycle = RuntimeRequestLifecycle::Completed;
                        if (state.logical_kv_reserved) {
                            logical_kv_tokens_in_use_ -= state.input.logical_kv_tokens;
                            state.logical_kv_reserved = false;
                        }
                        decision.cache_intents.push_back(
                            {"cache_intent_" + state.input.request_id + "_release",
                             state.input.request_id, "release", state.input.logical_kv_tokens, "",
                             ""});
                    } else {
                        state.lifecycle = RuntimeRequestLifecycle::DecodeReady;
                    }
                    if (state.lifecycle != RuntimeRequestLifecycle::Completed &&
                        config_.prefill_decode_separation) {
                        if (config_.wait_for_kv_handoff)
                            state.lifecycle = RuntimeRequestLifecycle::HandoffWaiting;
                        decision.cache_intents.push_back(
                            {"cache_intent_" + state.input.request_id + "_handoff",
                             state.input.request_id, "handoff", state.input.logical_kv_tokens,
                             "prefill_pool", "decode_pool"});
                    }
                } else {
                    state.lifecycle = RuntimeRequestLifecycle::PrefillReady;
                }
            } else if (state.lifecycle == RuntimeRequestLifecycle::DecodeRunning) {
                state.processed_decode_tokens = state.scheduled_token_end;
                state.scheduled_token_end = 0;
                if (state.processed_decode_tokens >= state.input.decode_tokens) {
                    state.lifecycle = RuntimeRequestLifecycle::Completed;
                    if (state.logical_kv_reserved) {
                        logical_kv_tokens_in_use_ -= state.input.logical_kv_tokens;
                        state.logical_kv_reserved = false;
                    }
                    decision.cache_intents.push_back(
                        {"cache_intent_" + state.input.request_id + "_release",
                         state.input.request_id, "release", state.input.logical_kv_tokens, "", ""});
                } else {
                    state.lifecycle = RuntimeRequestLifecycle::DecodeReady;
                }
            }
        }
        if (!found) {
            decision.result = TileSim::Core::contract_fail_closed(
                TileSim::Core::ErrorCategory::ContractViolation, "RUNTIME_COMPLETION_CALL_UNKNOWN",
                "completion must reference an outstanding model-execution call",
                trigger.completed_call_id);
            return decision;
        }
    }

    if (trigger.kind == RuntimeTriggerKind::KvHandoffCompleted) {
        // A completion is scoped to exactly one physical transfer, never a global readiness pulse.
        const auto found = trigger.target_request_ids.size() == 1
                               ? requests_.find(trigger.target_request_ids.front())
                               : requests_.end();
        if (found == requests_.end() ||
            found->second.lifecycle != RuntimeRequestLifecycle::HandoffWaiting ||
            trigger.completed_call_id != "cache_intent_" + found->first + "_handoff") {
            decision.result = Core::contract_fail_closed(
                Core::ErrorCategory::ContractViolation, "RUNTIME_HANDOFF_COMPLETION_INVALID",
                "completion must match a waiting request and handoff intent");
            return decision;
        }
        found->second.lifecycle = RuntimeRequestLifecycle::DecodeReady;
    }

    if (trigger.kind == RuntimeTriggerKind::KvOffloadCompleted ||
        trigger.kind == RuntimeTriggerKind::KvRestoreCompleted) {
        const auto found = trigger.target_request_ids.size() == 1
                               ? requests_.find(trigger.target_request_ids.front())
                               : requests_.end();
        const bool offload = trigger.kind == RuntimeTriggerKind::KvOffloadCompleted;
        if (found == requests_.end() || !found->second.logical_kv_reserved ||
            (offload ? (found->second.lifecycle != RuntimeRequestLifecycle::Preempted ||
                        found->second.kv_offloaded || found->second.needs_recompute ||
                         !found->second.offload_eligible)
                     : (found->second.lifecycle != RuntimeRequestLifecycle::RestoreWaiting ||
                        !found->second.kv_offloaded))) {
            decision.result = Core::contract_fail_closed(
                Core::ErrorCategory::ContractViolation, "RUNTIME_SWAP_COMPLETION_INVALID",
                "swap completion must match suspended/restoring ownership");
            return decision;
        }
        auto &state = found->second;
        if (offload) {
            logical_kv_tokens_in_use_ -= state.input.logical_kv_tokens;
            state.logical_kv_reserved = false;
        }
        state.kv_offloaded = offload;
        state.lifecycle =
            offload ? RuntimeRequestLifecycle::Queued : RuntimeRequestLifecycle::DecodeReady;
    }

    if (trigger.kind == RuntimeTriggerKind::NetworkFeedback) {
        std::string scope = trigger.feedback_domain;
        if (scope.empty() && trigger.target_request_ids.size() == 1)
            scope = "request:" + trigger.target_request_ids.front();
        const std::string source = trigger.feedback_id.empty() ? "legacy" : trigger.feedback_id;
        if (trigger.pressure_active) {
            const auto deadline = trigger.pressure_until_time_ps == 0
                                      ? std::numeric_limits<uint64_t>::max()
                                      : trigger.pressure_until_time_ps;
            if (trigger.target_request_ids.empty()) {
                network_pressure_sources_[scope][source] = deadline;
            } else {
                for (const auto &request_id : trigger.target_request_ids)
                    network_pressure_sources_["request:" + request_id][source] = deadline;
                if (!trigger.feedback_domain.empty())
                    network_pressure_sources_[trigger.feedback_domain][source] = deadline;
            }
        } else if (trigger.target_request_ids.empty() && scope.empty() &&
                   trigger.feedback_id.empty()) {
            network_pressure_sources_.clear();
        } else {
            for (const auto &request_id : trigger.target_request_ids)
                if (auto it = network_pressure_sources_.find("request:" + request_id);
                    it != network_pressure_sources_.end()) {
                    it->second.erase(source);
                    if (it->second.empty())
                        network_pressure_sources_.erase(it);
                }
            if (!trigger.feedback_domain.empty())
                if (auto it = network_pressure_sources_.find(trigger.feedback_domain);
                    it != network_pressure_sources_.end()) {
                    it->second.erase(source);
                    if (it->second.empty())
                        network_pressure_sources_.erase(it);
                }
            if (trigger.target_request_ids.empty() && !scope.empty())
                if (auto it = network_pressure_sources_.find(scope);
                    it != network_pressure_sources_.end()) {
                    it->second.erase(source);
                    if (it->second.empty())
                        network_pressure_sources_.erase(it);
                }
            if (trigger.target_request_ids.empty() && scope.empty() &&
                !trigger.feedback_id.empty())
                if (auto it = network_pressure_sources_.find("");
                    it != network_pressure_sources_.end()) {
                    it->second.erase(source);
                    if (it->second.empty())
                        network_pressure_sources_.erase(it);
                }
        }
    }
    if (trigger.kind == RuntimeTriggerKind::KvPressure) {
        const auto &domain = trigger.feedback_domain;
        if (trigger.pressure_active) kv_pressure_domains_.insert(domain);
        else kv_pressure_domains_.erase(domain);
    }

    if (trigger.kind == RuntimeTriggerKind::Preempt ||
        trigger.kind == RuntimeTriggerKind::Recover) {
        for (const std::string &request_id : trigger.target_request_ids) {
            const auto found = requests_.find(request_id);
            if (found == requests_.end()) {
                decision.result = TileSim::Core::contract_fail_closed(
                    TileSim::Core::ErrorCategory::ContractViolation,
                    "RUNTIME_PREEMPTION_REQUEST_UNKNOWN",
                    "preemption and recovery must reference a known request", request_id);
                return decision;
            }
            RequestState &state = found->second;
            if (trigger.kind == RuntimeTriggerKind::Preempt) {
                if (!is_active(state.lifecycle) ||
                    state.lifecycle == RuntimeRequestLifecycle::HandoffWaiting ||
                    state.lifecycle == RuntimeRequestLifecycle::RestoreWaiting) {
                    decision.result = TileSim::Core::contract_fail_closed(
                        TileSim::Core::ErrorCategory::ContractViolation,
                        "RUNTIME_PREEMPTION_STATE_INVALID",
                        "only an active request can be preempted", request_id);
                    return decision;
                }
                if (trigger.discard_kv) {
                    if (state.processed_prefill_tokens != state.input.prompt_tokens ||
                        !state.processed_decode_tokens || !state.outstanding_call_id.empty()) {
                        decision.result = Core::contract_fail_closed(Core::ErrorCategory::ContractViolation,
                            "RUNTIME_RECOMPUTE_BOUNDARY_REQUIRED", "discard requires a completed output boundary", request_id);
                        return decision;
                    }
                    if (state.logical_kv_reserved) logical_kv_tokens_in_use_ -= state.input.logical_kv_tokens;
                    state.logical_kv_reserved = false;
                    state.needs_recompute = true;
                }
                state.offload_eligible = !trigger.discard_kv &&
                    state.lifecycle == RuntimeRequestLifecycle::DecodeReady &&
                    state.processed_prefill_tokens == state.input.prompt_tokens &&
                    state.processed_decode_tokens > 0 && state.outstanding_call_id.empty();
                state.outstanding_call_id.clear();
                state.scheduled_token_end = 0;
                state.lifecycle = RuntimeRequestLifecycle::Preempted;
                decision.cache_intents.push_back({"cache_intent_" + request_id + "_retain",
                                                  request_id, trigger.discard_kv ? "discard_for_recompute" : "retain_for_recovery",
                                                  state.input.logical_kv_tokens, "", ""});
            } else {
                if (state.lifecycle != RuntimeRequestLifecycle::Preempted) {
                    decision.result = TileSim::Core::contract_fail_closed(
                        TileSim::Core::ErrorCategory::ContractViolation,
                        "RUNTIME_RECOVERY_STATE_INVALID",
                        "only a preempted request can be recovered", request_id);
                    return decision;
                }
                // Re-enter admission so recovery cannot exceed the active-request limit.
                // Its logical cache reservation remains held until final completion.
                state.lifecycle = RuntimeRequestLifecycle::Queued;
                decision.cache_intents.push_back({"cache_intent_" + request_id + "_restore",
                                                  request_id, "restore",
                                                  state.input.logical_kv_tokens, "", ""});
            }
        }
    }

    if (trigger.defer_dispatch) {
        decision.result = Core::contract_success();
        return decision;
    }

    std::map<std::string, uint64_t> available_prefixes;
    const auto prefix_length = [&](const RequestState *state) {
        const auto found = available_prefixes.find(state->input.request_id);
        return state->lifecycle == RuntimeRequestLifecycle::Queued &&
                       found != available_prefixes.end()
                   ? found->second
                   : state->input.prefix_reuse_tokens;
    };
    const auto request_precedes = [&](const RequestState *lhs, const RequestState *rhs) {
        if (running_first)
            return lhs->enqueue_order < rhs->enqueue_order;
        if (token_budget) {
            const bool lhs_decode = lhs->lifecycle == RuntimeRequestLifecycle::DecodeReady;
            const bool rhs_decode = rhs->lifecycle == RuntimeRequestLifecycle::DecodeReady;
            if (lhs_decode != rhs_decode) {
                const bool prefer_decode = mixed_batch || (fair && completed_prefill && decode_waited);
                return prefer_decode ? lhs_decode : !lhs_decode;
            }
        }
        if (profile_.scheduler_kind == EngineSchedulerKind::PrefixReuseFirst &&
            prefix_length(lhs) != prefix_length(rhs)) {
            return prefix_length(lhs) > prefix_length(rhs);
        }
        if (lhs->input.priority_class != rhs->input.priority_class) {
            return lhs->input.priority_class > rhs->input.priority_class;
        }
        if (profile_.scheduler_kind == EngineSchedulerKind::DecodeFirst) {
            const bool lhs_decode = lhs->lifecycle == RuntimeRequestLifecycle::DecodeReady;
            const bool rhs_decode = rhs->lifecycle == RuntimeRequestLifecycle::DecodeReady;
            if (lhs_decode != rhs_decode) {
                return lhs_decode;
            }
        }
        if (lhs->input.arrival_time_ps != rhs->input.arrival_time_ps) {
            return lhs->input.arrival_time_ps < rhs->input.arrival_time_ps;
        }
        return lhs->input.request_id < rhs->input.request_id;
    };

    const auto network_pressure_applies = [&](const RequestState *state) {
        const auto active = [&](const std::string &scope) {
            const auto found = network_pressure_sources_.find(scope);
            if (found == network_pressure_sources_.end())
                return false;
            return std::any_of(found->second.begin(), found->second.end(),
                               [&](const auto &source) {
                                   return source.second >= trigger.event_time_ps;
                               });
        };
        return active("") || active("request:" + state->input.request_id) ||
               (!state->input.placement_group_id.empty() &&
                active("domain:" + state->input.placement_group_id));
    };
    const auto next_tokens = [&](const RequestState &state) -> uint64_t {
        if (state.lifecycle == RuntimeRequestLifecycle::DecodeReady)
            return 1;
        const auto target = state.input.prompt_tokens +
            (state.needs_recompute && block ? state.processed_decode_tokens - 1 : 0);
        const auto remaining = target - state.processed_prefill_tokens;
        return config_.chunked_prefill_tokens ? std::min(config_.chunked_prefill_tokens, remaining)
                                              : remaining;
    };

    uint64_t active_count = 0;
    bool running_call = false;
    uint64_t admission_budget = config_.max_batch_tokens;
    for (const auto &[request_id, state] : requests_) {
        (void)request_id;
        if (is_active(state.lifecycle)) {
            ++active_count;
        }
        if (running_first) {
            running_call = running_call || !state.outstanding_call_id.empty();
            if (is_ready(state.lifecycle) &&
                (state.lifecycle == RuntimeRequestLifecycle::DecodeReady || !network_pressure_applies(&state)))
                admission_budget -= std::min(admission_budget, next_tokens(state));
        }
    }
    if (kv_pressure_domains_.empty() && !trigger.defer_admission &&
        (!running_first || (!running_call && admission_budget))) {
        std::vector<RequestState *> admission_candidates;
        for (auto &[request_id, state] : requests_) {
            (void)request_id;
            bool replay_eligible = true;
            if (config_.replay.enabled()) {
                replay_eligible = replay_cursor_ < config_.replay.calls.size();
                if (replay_eligible) {
                    const auto &ids = config_.replay.calls[replay_cursor_].request_ids;
                    replay_eligible = std::find(ids.begin(), ids.end(), request_id) != ids.end();
                }
            }
            if (replay_eligible && state.lifecycle == RuntimeRequestLifecycle::Queued &&
                state.input.arrival_time_ps <= trigger.event_time_ps) {
                admission_candidates.push_back(&state);
            }
        }
        if (config_.probe_prefix &&
            profile_.scheduler_kind == EngineSchedulerKind::PrefixReuseFirst &&
            active_count < config_.max_active_requests) {
            for (const auto *state : admission_candidates) {
                if (state->logical_kv_reserved || state->needs_recompute)
                    continue;
                try {
                    const auto tokens = config_.probe_prefix(state->input, trigger.event_time_ps);
                    if (tokens > state->input.prompt_tokens)
                        throw std::runtime_error("available prefix exceeds prompt");
                    available_prefixes.emplace(state->input.request_id, tokens);
                } catch (const std::exception &error) {
                    decision.result = Core::contract_fail_closed(
                        Core::ErrorCategory::ContractViolation, "RUNTIME_PREFIX_PROBE_FAILED",
                        error.what(), state->input.request_id);
                    return decision;
                }
            }
        }
        std::stable_sort(admission_candidates.begin(), admission_candidates.end(),
                         request_precedes);
        for (RequestState *state : admission_candidates) {
            if (active_count >= config_.max_active_requests ||
                (running_first && (!admission_budget || network_pressure_applies(state)))) {
                break;
            }
            if (!state->logical_kv_reserved &&
                state->input.logical_kv_tokens > kv_admission_limit - logical_kv_tokens_in_use_) {
                if (running_first)
                    break;
                continue;
            }
            if (config_.independent_execution_groups && !state->logical_kv_reserved) {
                const auto limit = config_.group_kv_capacity_tokens.at(state->input.placement_group_id);
                uint64_t occupied = 0;
                for (const auto &[_, other] : requests_)
                    if (other.logical_kv_reserved && other.input.placement_group_id == state->input.placement_group_id)
                        occupied += other.input.logical_kv_tokens;
                const auto available = static_cast<uint64_t>(std::floor(static_cast<long double>(limit) * config_.kv_admission_watermark));
                if (occupied > available || state->input.logical_kv_tokens > available - occupied) continue;
            }
            const std::string &request_id = state->input.request_id;
            if (!state->logical_kv_reserved) {
                if (config_.acquire_prefix && !state->needs_recompute) {
                    try {
                        const auto tokens =
                            config_.acquire_prefix(state->input, trigger.event_time_ps);
                        if (tokens > state->input.prompt_tokens)
                            throw std::runtime_error("acquired prefix exceeds prompt");
                        state->input.prefix_reuse_tokens = tokens;
                        state->processed_prefill_tokens = tokens;
                    } catch (const std::exception &error) {
                        decision.result = Core::contract_fail_closed(
                            Core::ErrorCategory::ContractViolation,
                            "RUNTIME_PREFIX_ACQUISITION_FAILED", error.what(), request_id);
                        return decision;
                    }
                }
                logical_kv_tokens_in_use_ += state->input.logical_kv_tokens;
                state->logical_kv_reserved = true;
                if (!block)
                    decision.cache_intents.push_back({"cache_intent_" + request_id + "_allocate",
                                                  request_id, "allocate",
                                                  state->input.logical_kv_tokens, "", ""});
            }
            if (state->kv_offloaded) {
                state->lifecycle = RuntimeRequestLifecycle::RestoreWaiting;
                ++active_count;
                decision.cache_intents.push_back({"cache_intent_" + request_id + "_swap_in",
                                                  request_id, "swap_in",
                                                  state->input.logical_kv_tokens, "", ""});
                continue;
            }
            if (state->processed_prefill_tokens >= state->input.prompt_tokens &&
                state->input.decode_tokens == 0) {
                state->lifecycle = RuntimeRequestLifecycle::Completed;
                logical_kv_tokens_in_use_ -= state->input.logical_kv_tokens;
                state->logical_kv_reserved = false;
                decision.cache_intents.push_back({"cache_intent_" + request_id + "_release",
                                                  request_id, "release",
                                                  state->input.logical_kv_tokens, "", ""});
                continue;
            }
            state->lifecycle = !state->needs_recompute && state->processed_prefill_tokens >= state->input.prompt_tokens
                                   ? RuntimeRequestLifecycle::DecodeReady
                                   : RuntimeRequestLifecycle::PrefillReady;
            if (block)
                decision.incremental_admissions.push_back(request_id);
            ++active_count;
            if (running_first)
                admission_budget -= std::min(admission_budget, next_tokens(*state));
        }
    }

    std::vector<RequestState *> ready;
    bool has_running_call = false;
    for (auto &[request_id, state] : requests_) {
        (void)request_id;
        has_running_call = has_running_call ||
                           state.lifecycle == RuntimeRequestLifecycle::PrefillRunning ||
                           state.lifecycle == RuntimeRequestLifecycle::DecodeRunning;
        if (is_ready(state.lifecycle) && state.outstanding_call_id.empty()) {
            ready.push_back(&state);
        }
    }

    if (config_.independent_execution_groups) {
        std::map<std::string,std::set<std::string>> running;
        for (const auto &[_, state] : requests_)
            if (!state.outstanding_call_id.empty())
                running[state.input.placement_group_id].insert(state.outstanding_call_id);
        ready.erase(std::remove_if(ready.begin(),ready.end(),[&](const auto *state){
            return running[state->input.placement_group_id].size() >= config_.max_inflight_calls_per_group;
        }),ready.end());
    } else if (has_running_call) {
        if (!config_.prefill_decode_separation || !config_.wait_for_kv_handoff) {
            ready.clear();
        } else {
            ready.erase(
                std::remove_if(ready.begin(), ready.end(),
                               [&](const RequestState *candidate) {
                                   const auto running =
                                       candidate->lifecycle == RuntimeRequestLifecycle::PrefillReady
                                           ? RuntimeRequestLifecycle::PrefillRunning
                                           : RuntimeRequestLifecycle::DecodeRunning;
                                   return std::any_of(requests_.begin(), requests_.end(),
                                                      [&](const auto &entry) {
                                                          return entry.second.lifecycle == running;
                                                      });
                               }),
                ready.end());
        }
    }

    std::stable_sort(ready.begin(), ready.end(), request_precedes);

    if (!network_pressure_sources_.empty()) {
        ready.erase(std::remove_if(ready.begin(), ready.end(),
                                   [&](RequestState *state) {
                                       return state->lifecycle !=
                                                  RuntimeRequestLifecycle::DecodeReady &&
                                              network_pressure_applies(state);
                                   }),
                    ready.end());
    }

    const Core::RuntimeReplayCall *replay_call = nullptr;
    const bool replay_recompute = config_.replay.enabled() && std::any_of(ready.begin(), ready.end(),
        [](const auto *state) { return state->needs_recompute; });
    if (replay_recompute)
        ready.erase(std::remove_if(ready.begin(), ready.end(), [](const auto *state) { return !state->needs_recompute; }), ready.end());
    if (config_.replay.enabled() && !replay_recompute) {
        ready.clear();
        if ((!has_running_call || config_.independent_execution_groups) && replay_cursor_ < config_.replay.calls.size()) {
            replay_call = &config_.replay.calls[replay_cursor_];
            if (replay_call->request_ids.size() > config_.max_batch_size ||
                replay_call->request_ids.size() > config_.max_active_requests) {
                decision.result = Core::contract_fail_closed(
                    Core::ErrorCategory::InvalidInput, "RUNTIME_REPLAY_BATCH_LIMIT",
                    "observed batch exceeds configured capacity");
                return decision;
            }
            for (const auto &id : replay_call->request_ids) {
                auto it = requests_.find(id);
                if (it == requests_.end() || !is_ready(it->second.lifecycle) ||
                    !it->second.outstanding_call_id.empty()) {
                    ready.clear();
                    break; // A future arrival or outstanding completion may make it ready.
                }
                auto &state = it->second;
                const bool prefill = state.lifecycle == RuntimeRequestLifecycle::PrefillReady;
                const auto begin =
                    prefill ? state.processed_prefill_tokens : state.processed_decode_tokens;
                const auto limit = prefill ? state.input.prompt_tokens : state.input.decode_tokens;
                if (prefill != replay_call->prefill || replay_call->token_begin.at(id) != begin ||
                    replay_call->token_end.at(id) > limit) {
                    decision.result = Core::contract_fail_closed(
                        Core::ErrorCategory::ContractViolation, "RUNTIME_REPLAY_TOKEN_WINDOW",
                        "recorded token window disagrees with request progress", id);
                    return decision;
                }
                if(config_.independent_execution_groups) {
                    std::set<std::string> running;
                    for(const auto& [_,other]:requests_)
                        if(other.input.placement_group_id==state.input.placement_group_id && !other.outstanding_call_id.empty())
                            running.insert(other.outstanding_call_id);
                    if(running.size()>=config_.max_inflight_calls_per_group) {
                        ready.clear();break;
                    }
                }
                ready.push_back(&state);
            }
            // Replay preserves the recorded batch shape, but live network
            // pressure remains a runtime scheduling constraint.  Keep the
            // replay cursor unchanged and retry the complete prefill batch
            // after its causal pressure source is relieved.
            if (replay_call != nullptr && replay_call->prefill &&
                std::any_of(ready.begin(), ready.end(), network_pressure_applies)) {
                ready.clear();
                replay_call = nullptr;
            }
        }
    }
    // Only the next iteration consumes KV. If no ready operation fits, prefer
    // a resident request and evict from the tail at a quiescent call boundary.
    // Waiting for a shorter request to finish takes precedence over eviction.
    const auto growth = [&](const RequestState &s, uint64_t budget) -> uint64_t {
        if (!block) return 0;
        const auto end = s.lifecycle == RuntimeRequestLifecycle::DecodeReady
            ? s.input.prompt_tokens + s.processed_decode_tokens
            : s.processed_prefill_tokens + std::min(next_tokens(s), budget);
        const uint64_t charge = ((end - 1) / block + 1) * block;
        return charge > s.input.logical_kv_tokens ? charge - s.input.logical_kv_tokens : 0;
    };
    if (block && !ready.empty()) {
        auto first = std::find_if(ready.begin(), ready.end(), [&](const auto *s) {
            return growth(*s, config_.max_batch_tokens) <= kv_admission_limit - logical_kv_tokens_in_use_;
        });
        if (first == ready.end()) {
            first = std::find_if(ready.begin(), ready.end(), [](const auto *s) {
                return s->input.logical_kv_tokens != 0;
            });
            if (first == ready.end()) first = ready.begin();
            const auto need = growth(**first, config_.max_batch_tokens);
            // Backpressure blocks dispatch, not reclamation of idle KV. Rebuild
            // the resident set only when no candidate fits the remaining pages.
            std::vector<RequestState *> residents;
            for (auto &[_, state] : requests_) {
                if (&state != *first && is_ready(state.lifecycle) &&
                    state.outstanding_call_id.empty() && state.logical_kv_reserved &&
                    state.input.logical_kv_tokens)
                    residents.push_back(&state);
            }
            std::stable_sort(residents.begin(), residents.end(), request_precedes);
            for (auto it = residents.rbegin(); it != residents.rend() &&
                 need > kv_admission_limit - logical_kv_tokens_in_use_; ++it) {
                auto &v = **it;
                const auto &id = v.input.request_id;
                decision.cache_intents.push_back({"discard_" + id + "_" + std::to_string(call_sequence_),
                    id, "discard_for_recompute", v.input.logical_kv_tokens, "", ""});
                logical_kv_tokens_in_use_ -= v.input.logical_kv_tokens;
                v.input.logical_kv_tokens = 0;
                v.logical_kv_reserved = false;
                v.needs_recompute = v.processed_decode_tokens != 0;
                v.processed_prefill_tokens = 0;
                v.lifecycle = RuntimeRequestLifecycle::Queued;
            }
            if (need > kv_admission_limit - logical_kv_tokens_in_use_) {
                decision.result = Core::contract_fail_closed(Core::ErrorCategory::InvalidInput,
                    "KV_NO_RUNNABLE_BLOCK", "cannot release enough resident KV for one step");
                return decision;
            }
        }
        ready.erase(ready.begin(), first);
    }
    if (!ready.empty()) {
        const bool decode_batch = ready.front()->lifecycle == RuntimeRequestLifecycle::DecodeReady;
        const std::string batch_model_id = ready.front()->input.model_id;
        const MoeRoutingMode batch_routing_mode = ready.front()->input.moe_routing_mode;
        const std::string batch_placement_group_id = ready.front()->input.placement_group_id;
        const std::string batch_disaggregation_group_id =
            ready.front()->input.disaggregation_group_id;
        const std::string batch_kv_handoff_id = ready.front()->input.kv_handoff_id;
        ModelExecutionCall call;
        call.recompute = ready.front()->needs_recompute;
        call.call_id = "model_call_" + std::to_string(call_sequence_++);
        call.batch_id = "batch_" + std::to_string(batch_sequence_++);
        call.iteration_id = "iteration_" + std::to_string(iteration_sequence_++);
        call.phase = decode_batch ? ModelCallPhase::Decode : ModelCallPhase::Prefill;
        if (replay_call) {
            call.call_id = replay_call->call_id;
            call.batch_id = replay_call->batch_id;
            call.iteration_id = replay_call->iteration_id;
        }
        if (call.recompute && config_.replay.enabled()) {
            std::set<std::string> calls, batches, iterations;
            for (const auto &recorded : config_.replay.calls) {
                calls.insert(recorded.call_id);
                batches.insert(recorded.batch_id);
                iterations.insert(recorded.iteration_id);
            }
            while (calls.count(call.call_id)) call.call_id += "::recompute";
            while (batches.count(call.batch_id)) call.batch_id += "::recompute";
            while (iterations.count(call.iteration_id)) call.iteration_id += "::recompute";
        }
        call.execution_pool = config_.prefill_decode_separation
                                  ? (decode_batch ? "decode_pool" : "prefill_pool")
                                  : "shared_pool";

        uint64_t tokens_left = config_.max_batch_tokens;
        for (RequestState *state : ready) {
            if (call.request_ids.size() >= config_.max_batch_size || (token_budget && tokens_left == 0)) {
                break;
            }
            const bool state_decode = state->lifecycle == RuntimeRequestLifecycle::DecodeReady;
            if (state->needs_recompute != call.recompute || (!mixed_batch && state_decode != decode_batch) ||
                state->input.model_id != batch_model_id ||
                state->input.moe_routing_mode != batch_routing_mode ||
                state->input.placement_group_id != batch_placement_group_id ||
                state->input.disaggregation_group_id != batch_disaggregation_group_id ||
                state->input.kv_handoff_id != batch_kv_handoff_id) {
                continue;
            }
            if (state->lifecycle == RuntimeRequestLifecycle::Queued) continue;
            if (prefill_first && !state_decode && !state->needs_recompute &&
                state->input.prompt_tokens - state->processed_prefill_tokens > tokens_left)
                break;
            const auto delta = growth(*state, tokens_left);
            if (delta > kv_admission_limit - logical_kv_tokens_in_use_) continue;
            if (delta) {
                state->input.logical_kv_tokens += delta;
                logical_kv_tokens_in_use_ += delta;
                const auto &id = state->input.request_id;
                decision.cache_intents.push_back({"grow_" + id + "_" + call.call_id,
                    id, "allocate", delta, "", ""});
            }
            call.request_ids.push_back(state->input.request_id);
            if (state->needs_recompute) {
                call.token_begin[state->input.request_id] = block ? state->processed_prefill_tokens : 0;
                call.token_end[state->input.request_id] = block
                    ? state->processed_prefill_tokens + std::min(next_tokens(*state), tokens_left)
                    : state->input.prompt_tokens + state->processed_decode_tokens - 1;
                state->scheduled_token_end = call.token_end[state->input.request_id];
                state->lifecycle = RuntimeRequestLifecycle::PrefillRunning;
            } else if (state_decode) {
                call.token_begin[state->input.request_id] = state->processed_decode_tokens;
                call.token_end[state->input.request_id] = state->processed_decode_tokens + 1;
                state->scheduled_token_end = call.token_end[state->input.request_id];
                state->lifecycle = RuntimeRequestLifecycle::DecodeRunning;
            } else {
                uint64_t chunk = replay_call ? replay_call->token_end.at(state->input.request_id) -
                                                   state->processed_prefill_tokens
                                             : next_tokens(*state);
                if (token_budget) chunk = std::min(chunk, tokens_left);
                call.token_begin[state->input.request_id] = state->processed_prefill_tokens;
                call.token_end[state->input.request_id] = state->processed_prefill_tokens + chunk;
                state->scheduled_token_end = call.token_end[state->input.request_id];
                state->lifecycle = RuntimeRequestLifecycle::PrefillRunning;
            }
            if (token_budget)
                tokens_left -= call.token_end.at(state->input.request_id) -
                               call.token_begin.at(state->input.request_id);
            if (mixed_batch && !state_decode) call.prefill_members.insert(state->input.request_id);
            state->outstanding_call_id = call.call_id;
            call.moe_routing_mode = state->input.moe_routing_mode;
            if (state->input.moe_routing_mode == MoeRoutingMode::OfflineObserved) {
                call.observed_routing_tables[state->input.request_id] =
                    state->observed_routing_table;
            }
        }
        if (!call.prefill_members.empty() && call.prefill_members.size() != call.request_ids.size())
            call.phase = ModelCallPhase::Mixed;
        else
            call.prefill_members.clear();
        if (replay_call) {
            if (call.request_ids != replay_call->request_ids) {
                decision.result = Core::contract_fail_closed(
                    Core::ErrorCategory::ContractViolation, "RUNTIME_REPLAY_BATCH_SCOPE",
                    "recorded members cannot share this model call");
                return decision;
            }
            ++replay_cursor_;
        }
        decision.ordered_request_ids = call.request_ids;
        decision.model_execution_calls.push_back(std::move(call));
    }

    decision.result = TileSim::Core::contract_success();
    return decision;
}

std::vector<RuntimeRequestSnapshot> RuntimeStateMachine::snapshot() const {
    std::vector<RuntimeRequestSnapshot> result;
    result.reserve(requests_.size());
    for (const auto &[request_id, state] : requests_) {
        result.push_back({request_id, state.lifecycle, state.processed_prefill_tokens,
                          state.processed_decode_tokens, state.outstanding_call_id});
    }
    return result;
}

std::string to_string(const RuntimeTriggerKind kind) {
    switch (kind) {
    case RuntimeTriggerKind::SchedulerTick:
        return "scheduler_tick";
    case RuntimeTriggerKind::RequestArrival:
        return "request_arrival";
    case RuntimeTriggerKind::ModelExecutionCompleted:
        return "model_execution_completed";
    case RuntimeTriggerKind::KvPressure:
        return "kv_pressure";
    case RuntimeTriggerKind::NetworkFeedback:
        return "network_feedback";
    case RuntimeTriggerKind::Preempt:
        return "preempt";
    case RuntimeTriggerKind::KvHandoffCompleted:
        return "kv_handoff_completed";
    case RuntimeTriggerKind::Recover:
        return "recover";
    case RuntimeTriggerKind::KvOffloadCompleted:
        return "kv_offload_completed";
    case RuntimeTriggerKind::KvRestoreCompleted:
        return "kv_restore_completed";
    }
    return "unknown";
}

std::string to_string(const RuntimeRequestLifecycle lifecycle) {
    switch (lifecycle) {
    case RuntimeRequestLifecycle::Queued:
        return "queued";
    case RuntimeRequestLifecycle::PrefillReady:
        return "prefill_ready";
    case RuntimeRequestLifecycle::PrefillRunning:
        return "prefill_running";
    case RuntimeRequestLifecycle::HandoffWaiting:
        return "handoff_waiting";
    case RuntimeRequestLifecycle::RestoreWaiting:
        return "restore_waiting";
    case RuntimeRequestLifecycle::DecodeReady:
        return "decode_ready";
    case RuntimeRequestLifecycle::DecodeRunning:
        return "decode_running";
    case RuntimeRequestLifecycle::Preempted:
        return "preempted";
    case RuntimeRequestLifecycle::Completed:
        return "completed";
    case RuntimeRequestLifecycle::Rejected:
        return "rejected";
    }
    return "unknown";
}

std::string to_string(const ModelCallPhase phase) {
    switch (phase) {
    case ModelCallPhase::Prefill:
        return "prefill";
    case ModelCallPhase::Decode:
        return "decode";
    case ModelCallPhase::Router:
        return "router";
    case ModelCallPhase::Mixed:
        return "mixed";
    }
    return "unknown";
}

std::string to_string(const MoeRoutingMode mode) {
    switch (mode) {
    case MoeRoutingMode::NotApplicable:
        return "not_applicable";
    case MoeRoutingMode::OfflineObserved:
        return "offline_observed";
    case MoeRoutingMode::OnlineDeferred:
        return "online_deferred";
    }
    return "unknown";
}

std::string RuntimeStateMachine::boundary_state_json() const {
    std::ostringstream out;
    out << "{\"logical_kv_tokens\":" << logical_kv_tokens_in_use_
        << ",\"replay_cursor\":" << replay_cursor_ << ",\"decision_sequence\":" << decision_sequence_
        << ",\"batch_sequence\":" << batch_sequence_ << ",\"iteration_sequence\":" << iteration_sequence_
        << ",\"call_sequence\":" << call_sequence_ << ",\"kv_pressure\":" << (!kv_pressure_domains_.empty() ? "true" : "false")
        << ",\"kv_pressure_domain_count\":" << kv_pressure_domains_.size()
        << ",\"requests\":[";
    bool first = true;
    for (const auto &[id, state] : requests_) {
        if (!first) out << ',';
        first = false;
        out << "{\"id\":\"" << Core::escape_json_string(id) << "\",\"lifecycle\":\"" << to_string(state.lifecycle)
            << "\",\"prefill_tokens\":" << state.processed_prefill_tokens
            << ",\"decode_tokens\":" << state.processed_decode_tokens
            << ",\"scheduled_token_end\":" << state.scheduled_token_end
            << ",\"logical_reserved\":" << (state.logical_kv_reserved ? "true" : "false")
            << ",\"outstanding_call\":\"" << Core::escape_json_string(state.outstanding_call_id) << '\"';
        if (profile_.scheduler_kind == EngineSchedulerKind::RunningFirstFcfs)
            out << ",\"engine_enqueue_order\":" << state.enqueue_order;
        out << '}';
    }
    out << "],\"pressure_scopes\":" << network_pressure_sources_.size() << "}";
    return out.str();
}

} // namespace Runtime
} // namespace TileSim
