#include "Core/RuntimeBatchLowering.h"

#include "S1_Runtime/EngineSemanticProfile.h"
#include "S1_Runtime/RuntimePolicy.h"
#include "S1_Runtime/RuntimeStateMachine.h"
#include "S3_Memory/KVMemory.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <queue>
#include <set>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

namespace TileSim {
namespace Core {

namespace {

bool is_supported_runtime_phase(const std::string& phase) {
    return phase == "prefill" || phase == "decode" || phase == "request";
}

bool is_versioned_engine_trace(const S1RuntimeTrace &trace) {
    return trace.engine_type != "legacy_generic";
}

bool uses_engine_state_machine(const S1RuntimeTrace &trace) {
    return is_versioned_engine_trace(trace) &&
           std::all_of(trace.requests.begin(), trace.requests.end(),
                       [](const S1RuntimeRequest &request) { return request.phase == "request"; });
}

bool is_versioned_replay_trace(const S1RuntimeTrace &trace) {
    return is_versioned_engine_trace(trace) && !uses_engine_state_machine(trace);
}

std::string contract_failure_message(const TileSim::Core::ContractResult &result,
                                     const std::string &context) {
    if (result.errors.empty()) {
        return context + " failed without a contract error";
    }
    return context + " failed: " + result.errors.front().code + ": " +
           result.errors.front().message;
}

TileSim::Runtime::MoeRoutingMode moe_routing_mode_from_string(const std::string &mode) {
    if (mode == "offline_observed") {
        return TileSim::Runtime::MoeRoutingMode::OfflineObserved;
    }
    if (mode == "online_deferred") {
        return TileSim::Runtime::MoeRoutingMode::OnlineDeferred;
    }
    return TileSim::Runtime::MoeRoutingMode::NotApplicable;
}

TileSim::Runtime::RequestPhase runtime_phase_from_string(const std::string& phase) {
    return phase == "decode" ? TileSim::Runtime::RequestPhase::Decode
                             : TileSim::Runtime::RequestPhase::Prefill;
}

std::string normalized_collective_type(const S1RuntimeRequest& request) {
    if (!request.collective_type.empty()) {
        return request.collective_type;
    }
    return request.phase == "decode" ? "AllReduce" : "AllGather";
}

std::string parallelism_kind_from_request(const S1RuntimeRequest& request) {
    return request.tp_degree > 1 ? "tensor_parallel" : "single_device";
}

uint64_t default_message_size_bytes(const S1RuntimeRequest& request) {
    if (request.message_size_bytes != 0) {
        return request.message_size_bytes;
    }

    const uint64_t tokens = request.phase == "decode" ? 1 : request.prompt_tokens;
    const uint64_t safe_tokens = tokens == 0 ? 1 : tokens;
    return safe_tokens * 2048;
}

std::string stable_execution_group_id(const TileSim::Runtime::BatchPlan& batch) {
    std::ostringstream out;
    out << TileSim::Runtime::to_string(batch.phase) << "::";
    for (size_t index = 0; index < batch.request_ids.size(); ++index) {
        if (index > 0) {
            out << "+";
        }
        out << batch.request_ids[index];
    }
    return out.str();
}

TileSim::Runtime::RuntimeRequestState build_runtime_request(const S1RuntimeRequest& request) {
    TileSim::Runtime::RuntimeRequestState runtime_request;
    runtime_request.request_id = request.request_id;
    runtime_request.arrival_time_ps = request.arrival_time_ps;
    runtime_request.prompt_tokens = static_cast<size_t>(request.prompt_tokens);
    runtime_request.decode_tokens = static_cast<size_t>(request.decode_tokens);
    runtime_request.remaining_decode_tokens = static_cast<size_t>(request.phase == "decode" ? request.decode_tokens : 0);
    runtime_request.kv_tokens = static_cast<size_t>(request.kv_tokens);
    runtime_request.priority_class = request.priority_class;
    runtime_request.phase = runtime_phase_from_string(request.phase);
    return runtime_request;
}

TileSim::Runtime::RuntimeRequestState* find_request(std::vector<TileSim::Runtime::RuntimeRequestState>& requests,
                                                    const std::string& request_id) {
    auto it = std::find_if(requests.begin(), requests.end(),
                           [&](const TileSim::Runtime::RuntimeRequestState& request) {
                               return request.request_id == request_id;
                           });
    if (it == requests.end()) {
        return nullptr;
    }
    return &(*it);
}

bool is_supported_batch_scheduler(const std::string& scheduler) {
    return scheduler == "decode_priority" || scheduler == "fifo" ||
           scheduler == "starvation_aware" || scheduler == "fabric_backpressure_aware";
}


std::string uniform_request_field(
    const std::vector<std::string>& request_ids,
    const std::unordered_map<std::string, S1RuntimeRequest>& request_sources,
    std::string S1RuntimeRequest::*field) {
    std::string value;
    bool initialized = false;
    for (const auto& request_id : request_ids) {
        const auto it = request_sources.find(request_id);
        if (it == request_sources.end()) {
            continue;
        }
        const std::string& candidate = it->second.*field;
        if (candidate.empty()) {
            continue;
        }
        if (!initialized) {
            value = candidate;
            initialized = true;
            continue;
        }
        if (value != candidate) {
            return "";
        }
    }
    return value;
}

TileSim::Runtime::BatchPlan retain_semantically_compatible_requests(
    TileSim::Runtime::BatchPlan plan,
    const std::unordered_map<std::string, S1RuntimeRequest> &request_sources) {
    if (plan.request_ids.size() < 2) {
        return plan;
    }
    const auto first_source = request_sources.find(plan.request_ids.front());
    if (first_source == request_sources.end()) {
        return plan;
    }

    const auto has_same_semantic_placement = [&](const std::string &request_id) {
        const auto source = request_sources.find(request_id);
        return source != request_sources.end() &&
               source->second.model_id == first_source->second.model_id &&
               source->second.placement_group_id == first_source->second.placement_group_id &&
               source->second.disaggregation_group_id ==
                   first_source->second.disaggregation_group_id &&
               source->second.kv_handoff_id == first_source->second.kv_handoff_id;
    };
    plan.request_ids.erase(std::remove_if(plan.request_ids.begin(), plan.request_ids.end(),
                                          [&](const std::string &request_id) {
                                              return !has_same_semantic_placement(request_id);
                                          }),
                           plan.request_ids.end());

    plan.reserved_kv_tokens = 0;
    for (const auto &request_id : plan.request_ids) {
        const auto source = request_sources.find(request_id);
        if (source != request_sources.end()) {
            plan.reserved_kv_tokens += static_cast<size_t>(source->second.kv_tokens);
        }
    }
    return plan;
}

TileSim::Runtime::BatchPlan build_batch_plan_for_scheduler(
    const std::string& scheduler,
    const std::vector<TileSim::Runtime::RuntimeRequestState>& active_requests,
    size_t max_batch_size,
    uint64_t current_time_ps,
    uint64_t prefill_starvation_threshold_ps,
    const TileSim::Runtime::RuntimePolicyState& policy_state) {
    if (scheduler == "fifo") {
        TileSim::Runtime::FifoBatchPlanner planner;
        return planner.build_plan(active_requests, max_batch_size);
    }
    if (scheduler == "starvation_aware") {
        TileSim::Runtime::StarvationAwareBatchPlanner planner;
        return planner.build_plan(
            active_requests, max_batch_size, current_time_ps, prefill_starvation_threshold_ps);
    }
    if (scheduler == "fabric_backpressure_aware") {
        TileSim::Runtime::FabricBackpressureAwareBatchPlanner planner;
        return planner.build_plan(active_requests, max_batch_size, policy_state);
    }

    TileSim::Runtime::DecodePriorityBatchPlanner planner;
    return planner.build_plan(active_requests, max_batch_size);
}

struct EngineScheduledAction {
    enum class Kind : std::uint8_t { Arrivals, Completion, KvPressure, NetworkPressure };

    uint64_t event_time_ps = 0;
    uint64_t sequence = 0;
    Kind kind = Kind::Arrivals;
    std::vector<S1RuntimeRequest> arrivals;
    std::string call_id;
    std::string pressure_owner_request_id;
    bool pressure_active = false;
};

struct EngineScheduledActionLater {
    bool operator()(const EngineScheduledAction &lhs, const EngineScheduledAction &rhs) const {
        if (lhs.event_time_ps != rhs.event_time_ps) {
            return lhs.event_time_ps > rhs.event_time_ps;
        }
        const auto action_rank = [](const EngineScheduledAction &action) {
            if ((action.kind == EngineScheduledAction::Kind::KvPressure ||
                 action.kind == EngineScheduledAction::Kind::NetworkPressure) &&
                action.pressure_active) {
                return 0;
            }
            if (action.kind == EngineScheduledAction::Kind::Arrivals) {
                return 1;
            }
            if ((action.kind == EngineScheduledAction::Kind::KvPressure ||
                 action.kind == EngineScheduledAction::Kind::NetworkPressure) &&
                !action.pressure_active) {
                return 3;
            }
            return 2;
        };
        const int lhs_rank = action_rank(lhs);
        const int rhs_rank = action_rank(rhs);
        if (lhs_rank != rhs_rank) {
            return lhs_rank > rhs_rank;
        }
        return lhs.sequence > rhs.sequence;
    }
};

uint64_t checked_add_time(const uint64_t lhs, const uint64_t rhs) {
    if (rhs > std::numeric_limits<uint64_t>::max() - lhs) {
        throw std::runtime_error("engine runtime event time exceeds uint64 range");
    }
    return lhs + rhs;
}

RuntimeLoweringResult lower_engine_trace(
    const S1RuntimeTrace &trace, const TileSim::Runtime::EngineSemanticProfile &profile,
    const std::vector<RuntimeKvPressureWindow> &kv_pressure_windows,
    const std::vector<RuntimeBatchCompletionConstraint> &batch_completion_constraints,
    const std::vector<RuntimeNetworkPressureWindow> &network_pressure_windows) {
    RuntimeLoweringResult result;
    result.s2_trace.trace_name =
        trace.trace_name.empty() ? "s1_engine_runtime_lowered" : trace.trace_name + "::lowered";
    result.s2_trace.runtime_engine_type = trace.engine_type;
    result.s2_trace.runtime_engine_semantic_version = trace.engine_semantic_version;
    result.s2_trace.trace_provenance = trace.trace_provenance;
    result.s2_trace.trace_provenance.trace_kind = "s2_execution";
    if (result.s2_trace.trace_provenance.generation_path.empty()) {
        result.s2_trace.trace_provenance.generation_path =
            "s1_engine_state_machine_to_s2_lowering";
    } else {
        result.s2_trace.trace_provenance.generation_path +=
            "->s1_engine_state_machine_to_s2_lowering";
    }
    result.event_trace.trace_name =
        trace.trace_name.empty() ? "s1_engine_runtime_events" : trace.trace_name + "::events";
    result.event_trace.engine_type = trace.engine_type;
    result.event_trace.engine_semantic_version = trace.engine_semantic_version;
    result.event_trace.semantic_profile_applied = true;

    TileSim::Runtime::RuntimeMachineConfig machine_config;
    machine_config.max_active_requests = trace.policy.max_active_requests;
    machine_config.max_batch_size = trace.policy.max_batch_size;
    machine_config.kv_capacity_tokens = trace.policy.kv_capacity_tokens;
    machine_config.initial_kv_tokens = trace.policy.initial_kv_tokens;
    machine_config.kv_admission_watermark = trace.policy.kv_admission_watermark;
    machine_config.chunked_prefill_tokens = trace.policy.chunked_prefill_tokens;
    machine_config.max_batch_tokens = trace.policy.max_batch_tokens;
    machine_config.prefill_decode_separation = trace.policy.prefill_decode_separation;
    // Offline structure conversion has no live physical network completion.
    machine_config.wait_for_kv_handoff = false;
    TileSim::Runtime::RuntimeStateMachine machine(profile, machine_config);

    std::unordered_map<std::string, S1RuntimeRequest> request_sources;
    std::map<std::string, RuntimeBatchCompletionConstraint> completion_constraints;
    for (const auto &request : trace.requests) {
        request_sources.emplace(request.request_id, request);
    }
    for (const auto &constraint : batch_completion_constraints) {
        if (constraint.batch_id.empty() ||
            !completion_constraints.emplace(constraint.batch_id, constraint).second) {
            throw std::runtime_error(
                "runtime batch completion constraints require unique non-empty IDs");
        }
    }

    uint64_t logical_step = 0;
    uint64_t action_sequence = 0;
    const auto emit_event = [&](const RuntimeEventKind kind, const std::string &request_id,
                                const std::string &batch_id, const uint64_t event_time_ps,
                                const uint64_t kv_tokens, const uint64_t active_requests,
                                const std::string &detail) {
        S1RuntimeEvent event;
        event.kind = kind;
        event.request_id = request_id;
        event.batch_id = batch_id;
        event.event_time_ps = event_time_ps;
        event.logical_step = logical_step;
        event.kv_tokens = kv_tokens;
        event.active_requests = active_requests;
        event.detail = detail;
        event.event_id = "runtime-lowering::" + std::to_string(logical_step++);
        result.event_trace.events.push_back(std::move(event));
    };

    std::priority_queue<EngineScheduledAction, std::vector<EngineScheduledAction>,
                        EngineScheduledActionLater>
        actions;
    std::vector<S1RuntimeRequest> ordered = trace.requests;
    std::stable_sort(ordered.begin(), ordered.end(), [](const auto &lhs, const auto &rhs) {
        if (lhs.arrival_time_ps != rhs.arrival_time_ps) {
            return lhs.arrival_time_ps < rhs.arrival_time_ps;
        }
        return lhs.request_id < rhs.request_id;
    });
    for (size_t begin = 0; begin < ordered.size();) {
        size_t end = begin + 1;
        while (end < ordered.size() &&
               ordered[end].arrival_time_ps == ordered[begin].arrival_time_ps) {
            ++end;
        }
        EngineScheduledAction action;
        action.event_time_ps = ordered[begin].arrival_time_ps;
        action.sequence = action_sequence++;
        action.kind = EngineScheduledAction::Kind::Arrivals;
        action.arrivals.assign(ordered.begin() + static_cast<std::ptrdiff_t>(begin),
                               ordered.begin() + static_cast<std::ptrdiff_t>(end));
        actions.push(std::move(action));
        begin = end;
    }
    for (const auto &window : kv_pressure_windows) {
        EngineScheduledAction start;
        start.event_time_ps = window.pressure_time_ps;
        start.sequence = action_sequence++;
        start.kind = EngineScheduledAction::Kind::KvPressure;
        start.pressure_owner_request_id = window.request_id;
        start.pressure_active = true;
        actions.push(std::move(start));
        if (window.has_relief_time) {
            EngineScheduledAction relief;
            relief.event_time_ps = window.relief_time_ps;
            relief.sequence = action_sequence++;
            relief.kind = EngineScheduledAction::Kind::KvPressure;
            relief.pressure_owner_request_id = window.request_id;
            relief.pressure_active = false;
            actions.push(std::move(relief));
        }
    }
    for (const auto &window : network_pressure_windows) {
        EngineScheduledAction start;
        start.event_time_ps = window.pressure_time_ps;
        start.sequence = action_sequence++;
        start.kind = EngineScheduledAction::Kind::NetworkPressure;
        start.pressure_active = true;
        actions.push(std::move(start));
        if (window.has_relief_time) {
            EngineScheduledAction relief;
            relief.event_time_ps = window.relief_time_ps;
            relief.sequence = action_sequence++;
            relief.kind = EngineScheduledAction::Kind::NetworkPressure;
            relief.pressure_active = false;
            actions.push(std::move(relief));
        }
    }

    std::map<std::string, TileSim::Runtime::ModelExecutionCall> outstanding_calls;
    std::map<std::string, std::string> last_node_by_request;
    std::map<std::string, std::string> node_id_by_call;
    std::map<std::string, std::vector<uint64_t>> pressure_windows_without_relief;
    for (const auto &window : kv_pressure_windows) {
        if (!window.has_relief_time) {
            pressure_windows_without_relief[window.request_id].push_back(window.pressure_time_ps);
        }
    }
    uint64_t active_network_pressure_windows = 0;
    uint64_t active_kv_pressure_windows = 0;
    std::set<std::string> kv_pressure_blocked_request_ids;

    const auto active_request_count = [&]() {
        uint64_t count = 0;
        for (const auto &snapshot : machine.snapshot()) {
            if (snapshot.lifecycle != TileSim::Runtime::RuntimeRequestLifecycle::Queued &&
                snapshot.lifecycle != TileSim::Runtime::RuntimeRequestLifecycle::Completed &&
                snapshot.lifecycle != TileSim::Runtime::RuntimeRequestLifecycle::Rejected) {
                ++count;
            }
        }
        return count;
    };

    const auto request_kv_tokens = [&](const std::string &request_id) {
        const auto found = request_sources.find(request_id);
        return found == request_sources.end() ? uint64_t{0} : found->second.kv_tokens;
    };

    const auto issue_decision = [&](const TileSim::Runtime::RuntimeDecision &decision,
                                    const uint64_t event_time_ps) {
        if (!decision.succeeded()) {
            throw std::runtime_error(contract_failure_message(decision.result,
                                                              "runtime state-machine decision"));
        }
        for (const auto &intent : decision.cache_intents) {
            if (intent.intent_kind == "allocate") {
                emit_event(RuntimeEventKind::Admit, intent.request_id, "", event_time_ps,
                           intent.token_count, active_request_count(),
                           "engine=" + trace.engine_type + ";profile=" +
                               trace.engine_semantic_version + ";cache_intent=" +
                               intent.intent_id);
            } else if (intent.intent_kind == "handoff") {
                emit_event(RuntimeEventKind::KVHandoffReady, intent.request_id, "", event_time_ps,
                           intent.token_count, active_request_count(), intent.intent_id);
            } else if (intent.intent_kind == "release") {
                const auto node = last_node_by_request.find(intent.request_id);
                emit_event(RuntimeEventKind::Complete, intent.request_id,
                           node == last_node_by_request.end() ? "" : node->second, event_time_ps,
                           0, active_request_count(),
                           "engine=" + trace.engine_type + ";profile=" +
                               trace.engine_semantic_version + ";cache_intent=" +
                               intent.intent_id);
            }
        }

        for (const auto &call : decision.model_execution_calls) {
            S2ExecutionNode node;
            node.node_id = call.call_id;
            node.model_execution_call_id = call.call_id;
            node.runtime_batch_id = call.batch_id;
            node.runtime_iteration_id = call.iteration_id;
            node.op_type = TileSim::Runtime::to_string(call.phase);
            node.execution_phase = node.op_type;
            node.execution_group_id = call.batch_id;
            node.parallelism_kind = "mixed";

            std::set<std::string> dependencies;
            for (const auto &request_id : call.request_ids) {
                const auto prior = last_node_by_request.find(request_id);
                if (prior != last_node_by_request.end()) {
                    dependencies.insert(prior->second);
                }
            }
            node.dependencies.assign(dependencies.begin(), dependencies.end());

            std::vector<std::string> request_ids = call.request_ids;
            node.placement_group_id = uniform_request_field(
                request_ids, request_sources,
                &S1RuntimeRequest::placement_group_id);
            node.disaggregation_group_id = uniform_request_field(
                request_ids, request_sources,
                &S1RuntimeRequest::disaggregation_group_id);
            node.kv_handoff_id = uniform_request_field(
                request_ids, request_sources, &S1RuntimeRequest::kv_handoff_id);
            if (trace.policy.prefill_decode_separation) {
                node.placement_group_id = call.execution_pool;
                if (node.disaggregation_group_id.empty() && call.request_ids.size() == 1) {
                    node.disaggregation_group_id = call.request_ids.front();
                }
                if (call.phase == TileSim::Runtime::ModelCallPhase::Decode &&
                    call.request_ids.size() == 1) {
                    const auto &source = request_sources.at(call.request_ids.front());
                    node.kv_handoff_id = source.kv_handoff_id.empty()
                                             ? call.request_ids.front() + "::prefill_to_decode"
                                             : source.kv_handoff_id;
                }
            }

            for (const auto &request_id : call.request_ids) {
                const auto &source = request_sources.at(request_id);
                S2CollectiveAnnotation collective;
                collective.collective_id = request_id + "::collective";
                collective.request_id = request_id;
                const bool decode_call =
                    call.phase == TileSim::Runtime::ModelCallPhase::Decode;
                const std::string &phase_collective_type =
                    decode_call ? source.decode_collective_type
                                : source.prefill_collective_type;
                collective.collective_type =
                    !phase_collective_type.empty()
                        ? phase_collective_type
                        : (!source.collective_type.empty()
                               ? source.collective_type
                               : (decode_call ? "AllReduce" : "AllGather"));
                collective.participants = source.participants;
                collective.execution_phase = node.execution_phase;
                collective.parallelism_kind = parallelism_kind_from_request(source);
                collective.execution_group_id = node.execution_group_id;
                collective.tp_degree = source.tp_degree;
                const auto prior = last_node_by_request.find(request_id);
                if (prior != last_node_by_request.end()) {
                    collective.dependency_node_id = prior->second;
                }
                const uint64_t phase_message_size_bytes =
                    decode_call ? source.decode_message_size_bytes
                                : source.prefill_message_size_bytes;
                if (phase_message_size_bytes != 0) {
                    collective.message_size_bytes = phase_message_size_bytes;
                } else if (source.message_size_bytes != 0) {
                    collective.message_size_bytes = source.message_size_bytes;
                } else {
                    const uint64_t token_count = call.token_end.at(request_id) -
                                                 call.token_begin.at(request_id);
                    collective.message_size_bytes = std::max(uint64_t{1}, token_count) * 2048;
                }
                node.collectives.push_back(std::move(collective));
            }
            if (!node.collectives.empty()) {
                const std::string first_kind = node.collectives.front().parallelism_kind;
                const bool uniform = std::all_of(
                    node.collectives.begin(), node.collectives.end(), [&](const auto &collective) {
                        return collective.parallelism_kind == first_kind;
                    });
                if (uniform) {
                    node.parallelism_kind = first_kind;
                }
            }

            emit_event(RuntimeEventKind::BatchIssue, "", node.node_id, event_time_ps, 0,
                       active_request_count(),
                       "engine=" + trace.engine_type + ";profile=" +
                           trace.engine_semantic_version + ";decision=" + decision.decision_id +
                           ";batch=" + call.batch_id + ";iteration=" + call.iteration_id +
                           ";model_call=" + call.call_id);
            for (const auto &request_id : call.request_ids) {
                last_node_by_request[request_id] = node.node_id;
            }
            node_id_by_call[call.call_id] = node.node_id;
            outstanding_calls.emplace(call.call_id, call);
            result.s2_trace.nodes.push_back(std::move(node));

            const auto constraint = completion_constraints.find(call.call_id);
            const uint64_t service_time_ps =
                constraint == completion_constraints.end() ? 1 : constraint->second.service_time_ps;
            EngineScheduledAction completion;
            completion.event_time_ps = checked_add_time(event_time_ps, service_time_ps);
            completion.sequence = action_sequence++;
            completion.kind = EngineScheduledAction::Kind::Completion;
            completion.call_id = call.call_id;
            actions.push(std::move(completion));
        }
    };

    while (!actions.empty()) {
        EngineScheduledAction action = actions.top();
        actions.pop();
        if (action.kind == EngineScheduledAction::Kind::Arrivals) {
            std::vector<TileSim::Runtime::RuntimeRequestInput> arrivals;
            arrivals.reserve(action.arrivals.size());
            for (const auto &request : action.arrivals) {
                emit_event(RuntimeEventKind::Arrival, request.request_id, "",
                           request.arrival_time_ps, request.kv_tokens, active_request_count(),
                           "engine=" + trace.engine_type + ";profile=" +
                               trace.engine_semantic_version);
                TileSim::Runtime::RuntimeRequestInput input;
                input.request_id = request.request_id;
                input.model_id = request.model_id;
                input.arrival_time_ps = request.arrival_time_ps;
                input.prompt_tokens = request.prompt_tokens;
                input.decode_tokens = request.decode_tokens;
                input.logical_kv_tokens = request.kv_tokens;
                input.prefix_reuse_tokens = request.prefix_reuse_tokens;
                input.priority_class = request.priority_class;
                input.placement_group_id = request.placement_group_id;
                input.disaggregation_group_id = request.disaggregation_group_id;
                input.kv_handoff_id = request.kv_handoff_id;
                input.moe_routing_mode = moe_routing_mode_from_string(request.moe_routing_mode);
                input.observed_expert_assignments = request.observed_expert_assignments;
                arrivals.push_back(std::move(input));
            }
            const auto decision = machine.advance(
                {TileSim::Runtime::RuntimeTriggerKind::RequestArrival, action.event_time_ps,
                 std::move(arrivals), "", false});
            issue_decision(decision, action.event_time_ps);
            if (active_kv_pressure_windows > 0) {
                for (const auto &snapshot : machine.snapshot()) {
                    if (snapshot.lifecycle != TileSim::Runtime::RuntimeRequestLifecycle::Queued ||
                        !kv_pressure_blocked_request_ids.insert(snapshot.request_id).second)
                        continue;
                    emit_event(RuntimeEventKind::MemoryBackpressure, snapshot.request_id, "",
                               action.event_time_ps, request_kv_tokens(snapshot.request_id),
                               active_request_count(), "s3_kv_pressure_admission_wait");
                }
            }
            continue;
        }

        if (action.kind == EngineScheduledAction::Kind::KvPressure) {
            if (action.pressure_active) {
                ++active_kv_pressure_windows;
                for (const auto &snapshot : machine.snapshot()) {
                    if (snapshot.lifecycle != TileSim::Runtime::RuntimeRequestLifecycle::Queued ||
                        !kv_pressure_blocked_request_ids.insert(snapshot.request_id).second)
                        continue;
                    emit_event(RuntimeEventKind::MemoryBackpressure, snapshot.request_id, "",
                               action.event_time_ps, request_kv_tokens(snapshot.request_id),
                               active_request_count(), "s3_kv_pressure_admission_wait");
                }
            } else if (active_kv_pressure_windows > 0) {
                --active_kv_pressure_windows;
            }
            if (!action.pressure_active && active_kv_pressure_windows == 0) {
                for (const auto &request_id : kv_pressure_blocked_request_ids)
                    emit_event(RuntimeEventKind::MemoryBackpressure, request_id, "",
                               action.event_time_ps, request_kv_tokens(request_id),
                               active_request_count(), "s3_kv_pressure_relief");
                kv_pressure_blocked_request_ids.clear();
            }
            const auto decision = machine.advance(
                {TileSim::Runtime::RuntimeTriggerKind::KvPressure, action.event_time_ps, {}, "",
                 active_kv_pressure_windows > 0});
            issue_decision(decision, action.event_time_ps);
            continue;
        }

        if (action.kind == EngineScheduledAction::Kind::NetworkPressure) {
            if (action.pressure_active) {
                ++active_network_pressure_windows;
            } else if (active_network_pressure_windows > 0) {
                --active_network_pressure_windows;
            }
            emit_event(RuntimeEventKind::FabricBackpressure, "", "", action.event_time_ps, 0,
                       active_request_count(),
                       active_network_pressure_windows > 0
                           ? "hosted_network_pressure_feedback"
                           : "hosted_network_pressure_relief");
            const auto decision = machine.advance(
                {TileSim::Runtime::RuntimeTriggerKind::NetworkFeedback, action.event_time_ps, {},
                 "", active_network_pressure_windows > 0});
            issue_decision(decision, action.event_time_ps);
            continue;
        }

        const auto call = outstanding_calls.find(action.call_id);
        if (call == outstanding_calls.end()) {
            throw std::runtime_error("engine completion references unknown model call " +
                                     action.call_id);
        }
        if (call->second.phase == TileSim::Runtime::ModelCallPhase::Decode) {
            for (const auto &request_id : call->second.request_ids) {
                emit_event(RuntimeEventKind::DecodeStep, request_id,
                           node_id_by_call.at(action.call_id), action.event_time_ps,
                           request_kv_tokens(request_id), active_request_count(),
                           "engine=" + trace.engine_type + ";model_call=" + action.call_id);
                const auto source = request_sources.find(request_id);
                const auto token_end = call->second.token_end.find(request_id);
                if (source != request_sources.end() &&
                    token_end != call->second.token_end.end() &&
                    token_end->second < source->second.decode_tokens) {
                    const uint64_t remaining_decode_tokens =
                        source->second.decode_tokens - token_end->second;
                    emit_event(RuntimeEventKind::KVGrow, request_id,
                               node_id_by_call.at(action.call_id), action.event_time_ps,
                               source->second.kv_tokens - remaining_decode_tokens,
                               active_request_count(), "logical_decode_kv_growth");
                }
            }
        }
        const auto decision = machine.advance(
            {TileSim::Runtime::RuntimeTriggerKind::ModelExecutionCompleted,
             action.event_time_ps, {}, action.call_id, false});
        const std::vector<std::string> completed_request_ids = call->second.request_ids;
        outstanding_calls.erase(call);
        issue_decision(decision, action.event_time_ps);

        for (const auto &request_id : completed_request_ids) {
            const auto snapshots = machine.snapshot();
            const auto snapshot = std::find_if(snapshots.begin(), snapshots.end(),
                                               [&](const auto &candidate) {
                                                   return candidate.request_id == request_id;
                                               });
            const auto pressure_windows = pressure_windows_without_relief.find(request_id);
            if (snapshot != snapshots.end() &&
                snapshot->lifecycle == TileSim::Runtime::RuntimeRequestLifecycle::Completed &&
                pressure_windows != pressure_windows_without_relief.end()) {
                for (const uint64_t pressure_time_ps : pressure_windows->second) {
                    EngineScheduledAction relief;
                    relief.event_time_ps = std::max(action.event_time_ps, pressure_time_ps);
                    relief.sequence = action_sequence++;
                    relief.kind = EngineScheduledAction::Kind::KvPressure;
                    relief.pressure_owner_request_id = request_id;
                    relief.pressure_active = false;
                    actions.push(std::move(relief));
                }
                pressure_windows_without_relief.erase(pressure_windows);
            }
        }
    }

    for (const auto &snapshot : machine.snapshot()) {
        if (snapshot.lifecycle != TileSim::Runtime::RuntimeRequestLifecycle::Completed) {
            throw std::runtime_error("engine runtime did not complete request " +
                                     snapshot.request_id);
        }
    }
    std::stable_sort(result.event_trace.events.begin(), result.event_trace.events.end(),
                     [](const auto &lhs, const auto &rhs) {
                         if (lhs.event_time_ps != rhs.event_time_ps) {
                             return lhs.event_time_ps < rhs.event_time_ps;
                         }
                         return lhs.logical_step < rhs.logical_step;
                     });
    for (size_t index = 0; index < result.event_trace.events.size(); ++index) {
        result.event_trace.events[index].logical_step = static_cast<uint64_t>(index);
    }
    return result;
}

} // namespace

void RuntimeBatchLowering::validate(const S1RuntimeTrace& trace, bool physical_resource_host) const {
    if (!physical_resource_host &&
        (trace.policy.max_batch_tokens || trace.engine_semantic_version == "vllm.v1.mixed_batch.v1" ||
         trace.engine_semantic_version == "vllm.v1.running_first_fcfs.v1" ||
         trace.engine_semantic_version == "vllm.0.5.prefill_budget.v1"))
        throw std::invalid_argument("iteration token budget requires the dense DES scenario entry");
    validate_runtime_interruptions(trace.runtime_interruptions);
    if (trace.policy.pressure_policy != "disabled" &&
        trace.policy.pressure_policy != "tilesim.incremental_recompute.v1" &&
        trace.policy.pressure_policy != "tilesim.priority_recompute.v1" &&
        trace.policy.pressure_policy != "tilesim.priority_swap.v1")
        throw std::runtime_error("RUNTIME_PRESSURE_POLICY_UNKNOWN");
    if (trace.policy.pressure_policy != "disabled" && !physical_resource_host)
        throw std::runtime_error("RUNTIME_PRESSURE_REQUIRES_PHYSICAL_HOST");
    if (!physical_resource_host && !trace.runtime_interruptions.empty())
        throw std::runtime_error("RUNTIME_INTERRUPTION_REQUIRES_PHYSICAL_HOST");
    if (trace.requests.empty()) {
        throw std::runtime_error("S1 runtime trace has no requests");
    }
    if (trace.policy.max_active_requests == 0) {
        throw std::runtime_error("S1 runtime trace policy.max_active_requests must be positive");
    }
    if (trace.policy.max_batch_size == 0) {
        throw std::runtime_error("S1 runtime trace policy.max_batch_size must be positive");
    }
    if (!is_supported_batch_scheduler(trace.policy.batch_scheduler)) {
        throw std::runtime_error(
            "S1 runtime trace policy.batch_scheduler must be fifo, decode_priority, starvation_aware, or fabric_backpressure_aware");
    }
    if (trace.policy.kv_capacity_tokens == 0) {
        throw std::runtime_error("S1 runtime trace policy.kv_capacity_tokens must be positive");
    }
    if (trace.policy.kv_admission_watermark <= 0.0 || trace.policy.kv_admission_watermark > 1.0) {
        throw std::runtime_error("S1 runtime trace policy.kv_admission_watermark must be in (0, 1]");
    }

    const bool versioned_engine = is_versioned_engine_trace(trace);
    const bool engine_state_machine = uses_engine_state_machine(trace);
    bool prefix_reuse_enabled = false;
    const std::set<std::string> unique_requested_features(trace.requested_features.begin(),
                                                          trace.requested_features.end());
    if (unique_requested_features.size() != trace.requested_features.size()) {
        throw std::runtime_error("S1 runtime requested_features must be unique");
    }
    if (!versioned_engine) {
        if (trace.engine_semantic_version != "legacy_generic.v1") {
            throw std::runtime_error(
                "legacy runtime identity must be legacy_generic/legacy_generic.v1");
        }
        if (!trace.requested_features.empty()) {
            throw std::runtime_error(
                "legacy_generic runtime cannot claim versioned engine features");
        }
    } else {
        const auto loaded = TileSim::Runtime::EngineSemanticProfileRegistry::load(
            trace.engine_type, trace.engine_semantic_version);
        if (!loaded.succeeded()) {
            throw std::runtime_error(
                contract_failure_message(loaded.result, "engine semantic profile load"));
        }
        const auto features =
            TileSim::Runtime::EngineSemanticProfileRegistry::validate_requested_features(
                loaded.profile, trace.requested_features);
        if (!features.succeeded()) {
            throw std::runtime_error(
                contract_failure_message(features, "engine requested-feature validation"));
        }
        if (uses_engine_state_machine(trace) &&
            std::find(trace.requested_features.begin(), trace.requested_features.end(),
                      "preemption_recompute") != trace.requested_features.end()) {
            throw std::runtime_error(
                "ENGINE_HOSTED_PREEMPTION_NOT_CONNECTED: hosted runtime lowering does not yet "
                "connect preempt and recover actions");
        }
        const auto requested_prefix_feature =
            std::find_if(trace.requested_features.begin(), trace.requested_features.end(),
                         [](const std::string &feature) {
                             return feature == "prefix_cache" || feature == "radix_prefix_cache";
                         });
        if (requested_prefix_feature != trace.requested_features.end()) {
            prefix_reuse_enabled =
                std::find(loaded.profile.supported_features.begin(),
                          loaded.profile.supported_features.end(), *requested_prefix_feature) !=
                loaded.profile.supported_features.end();
        }
        if (trace.policy.chunked_prefill_tokens != 0 &&
            std::find(trace.requested_features.begin(), trace.requested_features.end(),
                      "chunked_prefill") == trace.requested_features.end()) {
            throw std::runtime_error(
                "engine runtime chunked prefill must be declared in requested_features");
        }
        if (trace.policy.prefill_decode_separation &&
            std::find(trace.requested_features.begin(), trace.requested_features.end(),
                      "disaggregated_serving") == trace.requested_features.end()) {
            throw std::runtime_error(
                "engine runtime prefill/decode separation must be declared in requested_features");
        }
        const bool has_dynamic_requests = std::any_of(
            trace.requests.begin(), trace.requests.end(),
            [](const S1RuntimeRequest &request) { return request.phase == "request"; });
        const bool has_replay_phases = std::any_of(
            trace.requests.begin(), trace.requests.end(), [](const S1RuntimeRequest &request) {
                return request.phase == "prefill" || request.phase == "decode";
            });
        if (has_dynamic_requests && has_replay_phases) {
            throw std::runtime_error(
                "versioned engine trace cannot mix dynamic request inputs with observed replay phases");
        }
        if (has_replay_phases) {
            for (size_t index = 1; index < trace.requests.size(); ++index) {
                if (trace.requests[index].arrival_time_ps <
                    trace.requests[index - 1].arrival_time_ps) {
                    throw std::runtime_error(
                        "ENGINE_REPLAY_ORDER_INVALID: versioned observed replay records must be "
                        "ordered by nondecreasing arrival_time_ps");
                }
            }
        }
    }

    const bool versioned_replay = is_versioned_replay_trace(trace);
    std::unordered_map<std::string, bool> seen_request_ids;
    for (const auto& request : trace.requests) {
        if (request.request_id.empty()) {
            throw std::runtime_error("S1 runtime request is missing request_id");
        }
        if (!versioned_replay &&
            seen_request_ids.find(request.request_id) != seen_request_ids.end()) {
            throw std::runtime_error("S1 runtime request " + request.request_id + " is duplicated");
        }
        seen_request_ids[request.request_id] = true;
        if (!is_supported_runtime_phase(request.phase) ||
            (!versioned_engine && request.phase == "request")) {
            throw std::runtime_error(
                "S1 runtime request " + request.request_id + " has unsupported phase " + request.phase);
        }
        if (engine_state_machine && request.prompt_tokens == 0) {
            throw std::runtime_error("S1 engine runtime request " + request.request_id +
                                     " has zero prompt_tokens");
        }
        if (engine_state_machine) {
            if (request.decode_tokens >
                std::numeric_limits<uint64_t>::max() - request.prompt_tokens) {
                throw std::runtime_error(
                    "ENGINE_KV_RESERVATION_INCOMPLETE: S1 engine runtime request " +
                    request.request_id +
                    " prompt and decode token total exceeds uint64 range");
            }
            const uint64_t lifecycle_tokens = request.prompt_tokens + request.decode_tokens;
            if (request.kv_tokens < lifecycle_tokens) {
                throw std::runtime_error(
                    "ENGINE_KV_RESERVATION_INCOMPLETE: S1 engine runtime request " +
                    request.request_id + " must reserve logical KV for prompt and decode tokens");
            }
        }
        if (request.kv_tokens == 0) {
            throw std::runtime_error("S1 runtime request " + request.request_id + " has zero kv_tokens");
        }
        if (request.phase == "decode" && request.decode_tokens == 0) {
            throw std::runtime_error("S1 runtime request " + request.request_id + " has zero decode_tokens");
        }
        if (request.tp_degree <= 0) {
            throw std::runtime_error("S1 runtime request " + request.request_id + " has non-positive tp_degree");
        }
        if (request.participants.empty()) {
            throw std::runtime_error("S1 runtime request " + request.request_id + " has no participants");
        }
        if (request.participants.size() != static_cast<size_t>(request.tp_degree)) {
            throw std::runtime_error(
                "S1 runtime request " + request.request_id +
                " has participant count that does not match tp_degree");
        }
        if (request.automatic_prefix_cache &&
            (!versioned_engine || !prefix_reuse_enabled || !physical_resource_host ||
             !trace.dense_execution.enabled() || request.phase != "request"))
            throw std::runtime_error("ENGINE_AUTOMATIC_PREFIX_REQUIRES_PHYSICAL_DYNAMIC_HOST");
        if ((request.automatic_prefix_cache &&
             (request.prompt_token_ids.size() != request.prompt_tokens ||
              request.prefix_reuse_tokens || !request.prefix_source_request_id.empty())) ||
            (!request.automatic_prefix_cache && !request.prompt_token_ids.empty()))
            throw std::runtime_error("ENGINE_AUTOMATIC_PREFIX_TOKEN_INPUT_INVALID");
        if (request.prefix_reuse_tokens > request.prompt_tokens) {
            throw std::runtime_error("S1 runtime request " + request.request_id +
                                     " has prefix reuse beyond prompt length");
        }
        if (versioned_engine && request.prefix_reuse_tokens != 0 &&
            !prefix_reuse_enabled) {
            throw std::runtime_error(
                "ENGINE_PREFIX_REUSE_NOT_SUPPORTED: request " + request.request_id +
                " uses prefix reuse without a requested and profile-supported prefix-cache feature");
        }
        if (versioned_engine && request.prefix_reuse_tokens != 0 &&
            (!physical_resource_host || !trace.dense_execution.enabled() || request.prefix_source_request_id.empty())) {
            throw std::runtime_error(
                "ENGINE_PREFIX_REUSE_PHYSICAL_STATE_REQUIRED: request " + request.request_id +
                " cannot skip prefill until a stable prefix identity and data-ready physical KV "
                "residency are connected to hosted resource execution");
        }
        if (request.moe_routing_mode != "not_applicable" &&
            request.moe_routing_mode != "offline_observed" &&
            request.moe_routing_mode != "online_deferred") {
            throw std::runtime_error("S1 runtime request " + request.request_id +
                                     " has unsupported moe_routing_mode");
        }
        if (request.moe_routing_mode == "offline_observed" &&
            request.observed_expert_assignments.empty()) {
            throw std::runtime_error("S1 runtime request " + request.request_id +
                                     " requires observed expert assignments");
        }
        if (request.moe_routing_mode != "not_applicable" &&
            !(physical_resource_host && trace.dense_execution.moe_des.enabled && (request.moe_routing_mode == "online_deferred" || request.moe_routing_mode == "offline_observed"))) {
            throw std::runtime_error(
                "ENGINE_HOSTED_MOE_ROUTING_NOT_CONNECTED: S1 engine runtime request " +
                request.request_id +
                " requires execution-fragment router and expert expansion that is not connected "
                "to hosted S2 lowering");
        }
    }
}

RuntimeLoweringResult RuntimeBatchLowering::lower_with_events(
    const S1RuntimeTrace &trace, const std::vector<RuntimeKvPressureWindow> &kv_pressure_windows,
    const std::vector<RuntimeBatchCompletionConstraint> &batch_completion_constraints) const {
    return lower_with_events(trace, kv_pressure_windows, batch_completion_constraints, {});
}

RuntimeLoweringResult RuntimeBatchLowering::lower_with_events(
    const S1RuntimeTrace &trace, const std::vector<RuntimeKvPressureWindow> &kv_pressure_windows,
    const std::vector<RuntimeBatchCompletionConstraint> &batch_completion_constraints,
    const std::vector<RuntimeNetworkPressureWindow> &network_pressure_windows) const {
    validate(trace);
    if (trace.runtime_replay.enabled())
        throw std::runtime_error("RUNTIME_REPLAY_DENSE_HOST_REQUIRED");
    if (trace.dense_execution.enabled())
        throw std::runtime_error("DENSE_HOST_REQUIRED: model demands require the global DES host; legacy lowering would discard them");

    if (uses_engine_state_machine(trace)) {
        const auto loaded = TileSim::Runtime::EngineSemanticProfileRegistry::load(
            trace.engine_type, trace.engine_semantic_version);
        if (!loaded.succeeded()) {
            throw std::runtime_error(
                contract_failure_message(loaded.result, "engine semantic profile load"));
        }
        return lower_engine_trace(trace, loaded.profile, kv_pressure_windows,
                                  batch_completion_constraints, network_pressure_windows);
    }

    const bool preserve_observed_order = is_versioned_replay_trace(trace);
    std::vector<S1RuntimeRequest> ordered = trace.requests;
    std::unordered_map<std::string, std::string> logical_request_ids;
    if (preserve_observed_order) {
        for (size_t index = 0; index < ordered.size(); ++index) {
            const std::string internal_id =
                "__tilesim_replay_record_" + std::to_string(index);
            logical_request_ids.emplace(internal_id, ordered[index].request_id);
            ordered[index].request_id = internal_id;
        }
    }
    const auto logical_request_id = [&](const std::string &request_id) -> const std::string & {
        const auto found = logical_request_ids.find(request_id);
        return found == logical_request_ids.end() ? request_id : found->second;
    };
    std::unordered_set<std::string> emitted_replay_arrivals;
    std::unordered_map<std::string, size_t> replay_record_indices;
    std::unordered_map<std::string, size_t> last_replay_record_by_logical_id;
    if (preserve_observed_order) {
        for (size_t index = 0; index < ordered.size(); ++index) {
            replay_record_indices.emplace(ordered[index].request_id, index);
            last_replay_record_by_logical_id[logical_request_id(ordered[index].request_id)] = index;
        }
    }
    std::stable_sort(ordered.begin(), ordered.end(),
                     [](const S1RuntimeRequest& lhs, const S1RuntimeRequest& rhs) {
                         return lhs.arrival_time_ps < rhs.arrival_time_ps;
                     });

    TileSim::Runtime::RuntimePolicyState state;
    state.max_active_requests = static_cast<size_t>(trace.policy.max_active_requests);
    state.active_requests = 0;
    state.kv_admission_watermark = trace.policy.kv_admission_watermark;
    state.fabric_backpressure_active = trace.policy.fabric_backpressure_active;
    state.fabric_backpressure_delay_us = trace.policy.fabric_backpressure_delay_us;
    state.fabric_backpressure_throttle_threshold_us =
        trace.policy.fabric_backpressure_throttle_threshold_us;
    state.fabric_backpressure_prefill_batch_limit =
        static_cast<size_t>(trace.policy.fabric_backpressure_prefill_batch_limit);
    state.kv_state.config.capacity_tokens = static_cast<size_t>(trace.policy.kv_capacity_tokens);
    state.kv_state.config.page_size_tokens = static_cast<size_t>(trace.policy.kv_page_size_tokens);
    state.kv_state.config.fragmentation_overhead = trace.policy.kv_fragmentation_overhead;
    state.kv_state.config.long_context_threshold_tokens = static_cast<size_t>(trace.policy.long_context_threshold_tokens);
    state.kv_state.config.decode_penalty_per_threshold = trace.policy.decode_penalty_per_threshold;
    state.kv_state.used_tokens = static_cast<size_t>(trace.policy.initial_kv_tokens);

    TileSim::Runtime::BasicAdmissionController admission;
    TileSim::Memory::KVAllocator allocator;
    TileSim::Memory::KVPerformanceModel kv_performance_model;
    std::unordered_map<std::string, S1RuntimeRequest> request_sources;
    std::unordered_map<std::string, bool> pd_groups_with_prefill;
    for (const auto& request : ordered) {
        request_sources.emplace(request.request_id, request);
        if (request.phase == "prefill" && !request.disaggregation_group_id.empty()) {
            pd_groups_with_prefill[request.disaggregation_group_id] = true;
        }
    }
    std::unordered_map<std::string, uint64_t> pd_prefill_completion_time_ps;
    std::unordered_map<std::string, uint64_t> pd_handoff_ready_time_ps_by_request;
    uint64_t pd_handoff_queue_next_available_time_ps = 0;
    std::unordered_set<std::string> emitted_handoff_ready_requests;

    std::vector<TileSim::Runtime::RuntimeRequestState> pending;
    std::vector<TileSim::Runtime::RuntimeRequestState> active_requests;

    RuntimeLoweringResult result;
    result.s2_trace.trace_name = trace.trace_name.empty() ? "s1_runtime_lowered" : trace.trace_name + "::lowered";
    result.s2_trace.runtime_engine_type = trace.engine_type;
    result.s2_trace.runtime_engine_semantic_version = trace.engine_semantic_version;
    result.s2_trace.trace_provenance = trace.trace_provenance;
    result.s2_trace.trace_provenance.trace_kind = "s2_execution";
    if (result.s2_trace.trace_provenance.generation_path.empty()) {
        result.s2_trace.trace_provenance.generation_path = "s1_to_s2_lowering";
    }
    result.event_trace.trace_name =
        trace.trace_name.empty() ? "s1_runtime_events" : trace.trace_name + "::events";
    result.event_trace.engine_type = trace.engine_type;
    result.event_trace.engine_semantic_version = trace.engine_semantic_version;
    result.event_trace.semantic_profile_applied = false;

    std::string previous_node_id;
    size_t batch_index = 0;
    size_t next_arrival_index = 0;
    uint64_t current_time_ps = ordered.front().arrival_time_ps;
    uint64_t logical_step = 0;
    std::vector<RuntimeKvPressureWindow> ordered_pressure_windows = kv_pressure_windows;
    std::stable_sort(ordered_pressure_windows.begin(), ordered_pressure_windows.end(),
                     [](const RuntimeKvPressureWindow &lhs, const RuntimeKvPressureWindow &rhs) {
                         if (lhs.pressure_time_ps != rhs.pressure_time_ps) {
                             return lhs.pressure_time_ps < rhs.pressure_time_ps;
                         }
                         return lhs.request_id < rhs.request_id;
                     });
    std::unordered_set<std::string> admitted_request_ids;
    std::set<size_t> consumed_pressure_windows;
    std::optional<size_t> active_pressure_window;
    std::unordered_set<std::string> pressure_blocked_request_ids;
    std::map<std::string, uint64_t> completion_time_by_batch_id;
    for (const auto &constraint : batch_completion_constraints) {
        if (constraint.batch_id.empty() ||
            !completion_time_by_batch_id.emplace(constraint.batch_id, constraint.service_time_ps)
                 .second) {
            throw std::runtime_error(
                "runtime batch completion constraints require unique non-empty IDs");
        }
    }

    auto emit_event = [&](RuntimeEventKind kind,
                          const std::string& request_id,
                          const std::string& batch_id,
                          uint64_t event_time_ps,
                          uint64_t kv_tokens,
                          uint64_t active_requests_count,
                          const std::string& detail) {
        result.event_trace.events.push_back(
            {kind, request_id, batch_id, event_time_ps, logical_step++, kv_tokens, active_requests_count, detail});
    };

    const auto emit_s3_pressure_for_pending = [&]() {
        for (const auto &blocked_request : pending) {
            if (!pressure_blocked_request_ids.insert(blocked_request.request_id).second) {
                continue;
            }
            emit_event(RuntimeEventKind::MemoryBackpressure,
                       logical_request_id(blocked_request.request_id), "",
                       current_time_ps, static_cast<uint64_t>(blocked_request.kv_tokens),
                       static_cast<uint64_t>(state.active_requests), "s3_kv_pressure_feedback");
        }
    };

    const auto is_final_replay_record = [&](const std::string &request_id) {
        if (!preserve_observed_order) {
            return true;
        }
        const auto index = replay_record_indices.find(request_id);
        const auto last = last_replay_record_by_logical_id.find(logical_request_id(request_id));
        return index != replay_record_indices.end() && last != last_replay_record_by_logical_id.end() &&
               index->second == last->second;
    };

    const auto pressure_owner_is_active = [&](const std::string &request_id) {
        return std::any_of(active_requests.begin(), active_requests.end(),
                           [&](const auto &request) {
                               return logical_request_id(request.request_id) == request_id;
                           });
    };

    const auto activate_due_pressure = [&]() {
        if (active_pressure_window.has_value()) {
            return;
        }
        for (size_t index = 0; index < ordered_pressure_windows.size(); ++index) {
            if (consumed_pressure_windows.find(index) != consumed_pressure_windows.end()) {
                continue;
            }
            const auto &window = ordered_pressure_windows[index];
            if (window.pressure_time_ps > current_time_ps) {
                break;
            }
            if (admitted_request_ids.find(window.request_id) == admitted_request_ids.end()) {
                continue;
            }
            consumed_pressure_windows.insert(index);
            if (window.has_relief_time && window.relief_time_ps <= current_time_ps) {
                continue;
            }
            if (pressure_owner_is_active(window.request_id)) {
                active_pressure_window = index;
                return;
            }
        }
    };

    auto release_arrivals_up_to = [&](uint64_t time_ps) {
        while (next_arrival_index < ordered.size() && ordered[next_arrival_index].arrival_time_ps <= time_ps) {
            const auto& request = ordered[next_arrival_index];
            pending.push_back(build_runtime_request(request));
            if (!preserve_observed_order ||
                emitted_replay_arrivals.insert(logical_request_id(request.request_id)).second) {
                emit_event(RuntimeEventKind::Arrival,
                           logical_request_id(request.request_id),
                           "",
                           request.arrival_time_ps,
                           request.kv_tokens,
                           0,
                           request.phase);
            }
            ++next_arrival_index;
        }
    };

    const auto reset_to_baseline_state = [&](TileSim::Runtime::RuntimePolicyState& probe_state) {
        probe_state.active_requests = 0;
        probe_state.kv_state.used_tokens = static_cast<size_t>(trace.policy.initial_kv_tokens);
        probe_state.kv_state.reserved_tokens = 0;
        probe_state.kv_state.allocation_tokens.clear();
        probe_state.kv_state.allocation_reserved_tokens.clear();
        probe_state.kv_state.allocation_charged_tokens.clear();
        probe_state.kv_state.allocation_pages.clear();
        probe_state.kv_state.bank_used_tokens.clear();
    };

    auto decode_handoff_ready_time_ps = [&](const TileSim::Runtime::RuntimeRequestState& runtime_request) {
        const auto source_it = request_sources.find(runtime_request.request_id);
        if (source_it == request_sources.end()) {
            return runtime_request.arrival_time_ps;
        }
        const auto& source = source_it->second;
        if (source.phase != "decode" || source.kv_handoff_id.empty() || source.disaggregation_group_id.empty()) {
            return runtime_request.arrival_time_ps;
        }
        if (pd_groups_with_prefill.find(source.disaggregation_group_id) == pd_groups_with_prefill.end()) {
            return runtime_request.arrival_time_ps;
        }
        const auto cached_ready_it = pd_handoff_ready_time_ps_by_request.find(runtime_request.request_id);
        if (cached_ready_it != pd_handoff_ready_time_ps_by_request.end()) {
            return cached_ready_it->second;
        }
        const auto completion_it = pd_prefill_completion_time_ps.find(source.disaggregation_group_id);
        if (completion_it == pd_prefill_completion_time_ps.end()) {
            return std::numeric_limits<uint64_t>::max();
        }
        if (completion_it->second > std::numeric_limits<uint64_t>::max() - trace.policy.pd_handoff_delay_ps) {
            return std::numeric_limits<uint64_t>::max();
        }
        uint64_t ready_time_ps = completion_it->second + trace.policy.pd_handoff_delay_ps;
        if (trace.policy.pd_handoff_queue_service_ps > 0) {
            ready_time_ps = std::max(ready_time_ps, pd_handoff_queue_next_available_time_ps);
            if (ready_time_ps > std::numeric_limits<uint64_t>::max() - trace.policy.pd_handoff_queue_service_ps) {
                pd_handoff_queue_next_available_time_ps = std::numeric_limits<uint64_t>::max();
            } else {
                pd_handoff_queue_next_available_time_ps = ready_time_ps + trace.policy.pd_handoff_queue_service_ps;
            }
        }
        pd_handoff_ready_time_ps_by_request[runtime_request.request_id] = ready_time_ps;
        return ready_time_ps;
    };

    const auto next_pending_handoff_ready_time_ps = [&]() {
        uint64_t next_ready_time = std::numeric_limits<uint64_t>::max();
        for (const auto& request : pending) {
            const uint64_t ready_time = decode_handoff_ready_time_ps(request);
            if (ready_time > current_time_ps && ready_time < next_ready_time) {
                next_ready_time = ready_time;
            }
        }
        return next_ready_time;
    };

    release_arrivals_up_to(current_time_ps);

    while (next_arrival_index < ordered.size() || !pending.empty() || !active_requests.empty()) {
        if (active_pressure_window.has_value()) {
            const auto &window = ordered_pressure_windows[*active_pressure_window];
            const bool owner_still_active = pressure_owner_is_active(window.request_id);
            const bool relief_reached =
                window.has_relief_time && current_time_ps >= window.relief_time_ps;
            if (relief_reached || (!window.has_relief_time && !owner_still_active)) {
                active_pressure_window.reset();
            }
        }
        activate_due_pressure();

        bool admitted_any = false;
        if (active_pressure_window.has_value()) {
            emit_s3_pressure_for_pending();
        } else if (!preserve_observed_order || active_requests.empty()) {
            for (auto it = pending.begin(); it != pending.end();) {
                const uint64_t handoff_ready_time_ps = decode_handoff_ready_time_ps(*it);
                if (handoff_ready_time_ps > current_time_ps) {
                    if (preserve_observed_order) {
                        if (handoff_ready_time_ps == std::numeric_limits<uint64_t>::max()) {
                            throw std::runtime_error(
                                "ENGINE_REPLAY_HANDOFF_ORDER_BLOCKED: observed replay record " +
                                logical_request_id(it->request_id) +
                                " depends on a later record and cannot execute in trace order");
                        }
                        break;
                    }
                    ++it;
                    continue;
                }

                const auto source_it = request_sources.find(it->request_id);
                if (source_it != request_sources.end() && source_it->second.phase == "decode" &&
                    !source_it->second.kv_handoff_id.empty() &&
                    emitted_handoff_ready_requests.insert(it->request_id).second) {
                    emit_event(RuntimeEventKind::KVHandoffReady,
                               logical_request_id(it->request_id), "",
                               current_time_ps, static_cast<uint64_t>(it->kv_tokens),
                               static_cast<uint64_t>(state.active_requests),
                               source_it->second.kv_handoff_id);
                }

                const auto decision = admission.evaluate(*it, state);
                if (!decision.admitted) {
                    if (decision.reason == "kv_pressure_admission_limit") {
                        emit_event(RuntimeEventKind::MemoryBackpressure,
                                   logical_request_id(it->request_id), "",
                                   current_time_ps, static_cast<uint64_t>(it->kv_tokens),
                                   static_cast<uint64_t>(state.active_requests), decision.reason);
                    }
                    if (preserve_observed_order) {
                        break;
                    }
                    ++it;
                    continue;
                }

                const auto allocation = allocator.try_allocate(
                    state.kv_state, it->request_id, it->kv_tokens, decision.reserved_kv_tokens);
                if (!allocation.allocated) {
                    throw std::runtime_error(
                        "S1 runtime request " + it->request_id +
                        " failed allocation after admission: " + allocation.reason);
                }

                const std::string admitted_request_id = it->request_id;
                it->charged_kv_tokens = allocation.charged_tokens;
                it->reserved_kv_tokens = allocation.reserved_tokens;
                active_requests.push_back(*it);
                state.active_requests += 1;
                emit_event(RuntimeEventKind::Admit, logical_request_id(admitted_request_id), "",
                           current_time_ps, static_cast<uint64_t>(it->kv_tokens),
                           static_cast<uint64_t>(state.active_requests), "admitted");
                admitted_any = true;
                it = pending.erase(it);
                admitted_request_ids.insert(logical_request_id(admitted_request_id));
                activate_due_pressure();
                if (preserve_observed_order || active_pressure_window.has_value() ||
                    state.active_requests >= state.max_active_requests) {
                    break;
                }
            }
        }
        if (active_pressure_window.has_value()) {
            emit_s3_pressure_for_pending();
        }

        if (active_requests.empty()) {
            uint64_t next_progress_time_ps = std::numeric_limits<uint64_t>::max();
            if (next_arrival_index < ordered.size()) {
                next_progress_time_ps = std::min(next_progress_time_ps, ordered[next_arrival_index].arrival_time_ps);
            }
            next_progress_time_ps = std::min(next_progress_time_ps, next_pending_handoff_ready_time_ps());
            if (active_pressure_window.has_value()) {
                const auto &window = ordered_pressure_windows[*active_pressure_window];
                if (window.has_relief_time && window.relief_time_ps > current_time_ps) {
                    next_progress_time_ps = std::min(next_progress_time_ps, window.relief_time_ps);
                }
            }
            if (next_progress_time_ps != std::numeric_limits<uint64_t>::max()) {
                current_time_ps = std::max(current_time_ps, next_progress_time_ps);
                release_arrivals_up_to(current_time_ps);
                continue;
            }

            if (!pending.empty() && !admitted_any) {
                TileSim::Runtime::RuntimePolicyState probe_state = state;
                reset_to_baseline_state(probe_state);
                if (preserve_observed_order) {
                    const auto decision = admission.evaluate(pending.front(), probe_state);
                    if (!decision.admitted) {
                        throw std::runtime_error(
                            "ENGINE_REPLAY_CAPACITY_BLOCKED: observed replay record " +
                            logical_request_id(pending.front().request_id) +
                            " cannot be admitted in trace order: " +
                            decision.reason);
                    }
                }
                for (const auto& request : pending) {
                    const auto decision = admission.evaluate(request, probe_state);
                    if (!decision.admitted) {
                        emit_event(RuntimeEventKind::Reject,
                                   logical_request_id(request.request_id),
                                   "",
                                   current_time_ps,
                                   static_cast<uint64_t>(request.kv_tokens),
                                   0,
                                   decision.reason);
                    }
                }
                pending.clear();
            }
            continue;
        }

        auto batch = build_batch_plan_for_scheduler(
            preserve_observed_order ? "fifo" : trace.policy.batch_scheduler, active_requests,
            preserve_observed_order ? size_t{1}
                                    : static_cast<size_t>(trace.policy.max_batch_size), current_time_ps,
            trace.policy.prefill_starvation_threshold_ps, state);
        batch = retain_semantically_compatible_requests(std::move(batch), request_sources);
        if (batch.request_ids.empty()) {
            continue;
        }

        S2ExecutionNode node;
        const std::string replay_identity =
            "replay_record_" + std::to_string(batch_index);
        const std::string execution_group_id =
            preserve_observed_order
                ? TileSim::Runtime::to_string(batch.phase) + "::" +
                      logical_request_id(batch.request_ids.front()) + "::" + replay_identity
                : stable_execution_group_id(batch);
        node.node_id = batch.batch_id.empty()
            ? "runtime_batch_" + std::to_string(batch_index)
            : batch.batch_id + "_" + std::to_string(batch_index);
        if (preserve_observed_order) {
            node.model_execution_call_id = replay_identity + "::model_call";
            node.runtime_batch_id = replay_identity + "::batch";
            node.runtime_iteration_id = replay_identity + "::iteration";
        }
        batch_index += 1;
        uint64_t batch_completion_time_ps = current_time_ps;
        const auto constrained_completion_it = completion_time_by_batch_id.find(node.node_id);
        if (constrained_completion_it != completion_time_by_batch_id.end()) {
            if (constrained_completion_it->second >
                std::numeric_limits<uint64_t>::max() - current_time_ps) {
                throw std::runtime_error("runtime batch completion time exceeds uint64 range");
            }
            batch_completion_time_ps = current_time_ps + constrained_completion_it->second;
        }
        node.op_type = TileSim::Runtime::to_string(batch.phase);
        node.execution_phase = node.op_type;
        node.execution_group_id = execution_group_id;
        node.placement_group_id = uniform_request_field(
            batch.request_ids, request_sources, &S1RuntimeRequest::placement_group_id);
        node.disaggregation_group_id = uniform_request_field(
            batch.request_ids, request_sources, &S1RuntimeRequest::disaggregation_group_id);
        node.kv_handoff_id = uniform_request_field(
            batch.request_ids, request_sources, &S1RuntimeRequest::kv_handoff_id);
        node.parallelism_kind = "mixed";
        if (!previous_node_id.empty()) {
            node.dependencies.push_back(previous_node_id);
        }
        emit_event(RuntimeEventKind::BatchIssue,
                   preserve_observed_order
                       ? logical_request_id(batch.request_ids.front())
                       : "",
                   node.node_id,
                   current_time_ps,
                   static_cast<uint64_t>(batch.reserved_kv_tokens),
                   static_cast<uint64_t>(state.active_requests),
                   node.op_type);

        for (const auto& request_id : batch.request_ids) {
            auto source_it = request_sources.find(request_id);
            auto* runtime_request = find_request(active_requests, request_id);
            if (source_it == request_sources.end() || runtime_request == nullptr) {
                continue;
            }

            S2CollectiveAnnotation collective;
            const std::string &logical_id = logical_request_id(request_id);
            collective.collective_id = preserve_observed_order
                                           ? node.node_id + "::" + logical_id + "::collective"
                                           : request_id + "::collective";
            collective.request_id = logical_id;
            collective.collective_type = normalized_collective_type(source_it->second);
            collective.participants = source_it->second.participants;
            collective.message_size_bytes = default_message_size_bytes(source_it->second);
            collective.execution_phase = source_it->second.phase;
            collective.parallelism_kind = parallelism_kind_from_request(source_it->second);
            collective.execution_group_id = node.execution_group_id;
            collective.tp_degree = source_it->second.tp_degree;
            if (runtime_request->phase == TileSim::Runtime::RequestPhase::Decode) {
                const auto kv_estimate = kv_performance_model.estimate_decode_cost(
                    state.kv_state, runtime_request->kv_tokens);
                collective.kv_service_factor = kv_estimate.decode_slowdown_factor;
                if (!std::isfinite(collective.kv_service_factor) || collective.kv_service_factor < 1.0)
                    throw std::invalid_argument("invalid decode KV service factor");
                emit_event(RuntimeEventKind::DecodeStep, logical_id, node.node_id,
                           batch_completion_time_ps,
                           static_cast<uint64_t>(runtime_request->kv_tokens),
                           static_cast<uint64_t>(state.active_requests), "decode");
            }
            collective.dependency_node_id = previous_node_id;
            node.collectives.push_back(collective);
        }

        if (!node.collectives.empty()) {
            bool uniform_parallelism = true;
            const std::string first_parallelism_kind = node.collectives.front().parallelism_kind;
            for (const auto& collective : node.collectives) {
                if (collective.parallelism_kind != first_parallelism_kind) {
                    uniform_parallelism = false;
                    break;
                }
            }
            if (uniform_parallelism) {
                node.parallelism_kind = first_parallelism_kind;
            }
        }

        if (!node.collectives.empty()) {
            previous_node_id = node.node_id;
            result.s2_trace.nodes.push_back(node);
        }

        current_time_ps = batch_completion_time_ps;
        for (const auto& request_id : batch.request_ids) {
            auto request_it = std::find_if(active_requests.begin(), active_requests.end(),
                                           [&](const TileSim::Runtime::RuntimeRequestState& request) {
                                               return request.request_id == request_id;
                                           });
            if (request_it == active_requests.end()) {
                continue;
            }

            if (request_it->phase == TileSim::Runtime::RequestPhase::Prefill) {
                const auto source_it = request_sources.find(request_it->request_id);
                if (source_it != request_sources.end() && !source_it->second.disaggregation_group_id.empty()) {
                    const auto& group_id = source_it->second.disaggregation_group_id;
                    const auto completion_it = pd_prefill_completion_time_ps.find(group_id);
                    if (completion_it == pd_prefill_completion_time_ps.end() || completion_it->second < current_time_ps) {
                        pd_prefill_completion_time_ps[group_id] = current_time_ps;
                    }
                }
                allocator.release(state.kv_state, request_it->request_id);
                state.active_requests -= 1;
                if (is_final_replay_record(request_it->request_id)) {
                    emit_event(RuntimeEventKind::Complete,
                               logical_request_id(request_it->request_id),
                               node.node_id,
                               current_time_ps,
                               0,
                               static_cast<uint64_t>(state.active_requests),
                               "prefill_complete");
                }
                active_requests.erase(request_it);
                continue;
            }

            if (request_it->remaining_decode_tokens == 0) {
                allocator.release(state.kv_state, request_it->request_id);
                state.active_requests -= 1;
                if (is_final_replay_record(request_it->request_id)) {
                    emit_event(RuntimeEventKind::Complete,
                               logical_request_id(request_it->request_id),
                               node.node_id,
                               current_time_ps,
                               0,
                               static_cast<uint64_t>(state.active_requests),
                               "decode_complete");
                }
                active_requests.erase(request_it);
                continue;
            }

            request_it->remaining_decode_tokens -= 1;
            if (request_it->remaining_decode_tokens == 0) {
                allocator.release(state.kv_state, request_it->request_id);
                state.active_requests -= 1;
                if (is_final_replay_record(request_it->request_id)) {
                    emit_event(RuntimeEventKind::Complete,
                               logical_request_id(request_it->request_id),
                               node.node_id,
                               current_time_ps,
                               0,
                               static_cast<uint64_t>(state.active_requests),
                               "decode_complete");
                }
                active_requests.erase(request_it);
                continue;
            }

            const auto growth = allocator.try_grow(state.kv_state, request_it->request_id, 1);
            if (!growth.allocated) {
                throw std::runtime_error("decode kv growth failed for request " +
                                         request_it->request_id + ": " + growth.reason);
            }
            request_it->kv_tokens += 1;
            request_it->charged_kv_tokens += growth.charged_tokens;
            emit_event(RuntimeEventKind::KVGrow,
                       logical_request_id(request_it->request_id),
                       node.node_id,
                       current_time_ps,
                       static_cast<uint64_t>(request_it->kv_tokens),
                       static_cast<uint64_t>(state.active_requests),
                       "decode_kv_growth");
        }

        current_time_ps += 1;
        release_arrivals_up_to(current_time_ps);
    }

    std::stable_sort(result.event_trace.events.begin(), result.event_trace.events.end(),
                     [](const auto &lhs, const auto &rhs) {
                         if (lhs.event_time_ps != rhs.event_time_ps) {
                             return lhs.event_time_ps < rhs.event_time_ps;
                         }
                         return lhs.logical_step < rhs.logical_step;
                     });
    for (size_t index = 0; index < result.event_trace.events.size(); ++index) {
        result.event_trace.events[index].logical_step = static_cast<uint64_t>(index);
    }

    if (result.s2_trace.nodes.empty()) {
        throw std::runtime_error("S1 runtime lowering produced no execution nodes");
    }

    return result;
}

RuntimeLoweringResult RuntimeBatchLowering::lower_with_events(const S1RuntimeTrace &trace) const {
    return lower_with_events(trace, {}, {});
}

RuntimeLoweringResult RuntimeBatchLowering::lower_with_events(
    const S1RuntimeTrace &trace,
    const std::vector<RuntimeKvPressureWindow> &kv_pressure_windows) const {
    return lower_with_events(trace, kv_pressure_windows, {});
}

S2ExecutionTrace RuntimeBatchLowering::lower(const S1RuntimeTrace& trace) const {
    return lower_with_events(trace).s2_trace;
}

} // namespace Core
} // namespace TileSim
