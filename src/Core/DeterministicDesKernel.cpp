#include "Core/DesCommitStream.h"

#include <algorithm>
#include <exception>
#include <iomanip>
#include <queue>
#include <set>
#include <unordered_map>
#include <sstream>

namespace TileSim {
namespace Core {
namespace {

int boundary_rank(const StableSimulationBoundary boundary) {
    return static_cast<int>(boundary);
}

bool outside_start_scope(const DesRunConfiguration &configuration,
                         const SimulationEventIngressRecord &record) {
    const bool bounded = configuration.start_boundary != StableSimulationBoundary::Unspecified ||
                         configuration.stop_boundary != StableSimulationBoundary::Unspecified;
    if (bounded && record.boundary == StableSimulationBoundary::Unspecified)
        return true;
    return configuration.start_boundary != StableSimulationBoundary::Unspecified &&
           boundary_rank(record.boundary) < boundary_rank(configuration.start_boundary);
}

int origin_priority(const SimulationEventOrigin origin) {
    switch (origin) {
    case SimulationEventOrigin::NetworkHardwareResources:
        return 0;
    case SimulationEventOrigin::CollectiveSemantics:
        return 1;
    case SimulationEventOrigin::DevicePerformanceModel:
        return 2;
    case SimulationEventOrigin::KvCacheModel:
        return 3;
    case SimulationEventOrigin::ExecutionSemantics:
        return 4;
    case SimulationEventOrigin::InferenceRuntime:
        return 5;
    }
    return 6;
}

bool event_less_impl(const SimulationEventIngressRecord &lhs,
                     const SimulationEventIngressRecord &rhs) {
    if (lhs.event.event_time_ps != rhs.event.event_time_ps) {
        return lhs.event.event_time_ps < rhs.event.event_time_ps;
    }
    const int lhs_priority = origin_priority(lhs.origin);
    const int rhs_priority = origin_priority(rhs.origin);
    if (lhs_priority != rhs_priority) {
        return lhs_priority < rhs_priority;
    }
    return lhs.event.event_id < rhs.event.event_id;
}

bool valid_event(const SimulationEventIngressRecord &record) {
    const auto &event = record.event;
    return event.header.schema_version == kPlatformContractSchemaVersion &&
           event.header.contract_kind == "simulation_event" && !event.event_id.empty() &&
           event.header.object_id == event.event_id && !event.subject_id.empty() &&
           !event.event_kind.empty();
}

uint64_t fnv1a(const std::string &value, uint64_t hash = 1469598103934665603ULL) {
    for (const unsigned char byte : value) {
        hash ^= byte;
        hash *= 1099511628211ULL;
    }
    return hash;
}

uint64_t append_digest(uint64_t hash, const SimulationEventIngressRecord &record) {
    const auto &event = record.event;
    std::ostringstream canonical;
    canonical << to_string(record.boundary) << '\x1f' << to_string(record.origin) << '\x1f'
              << event.event_id << '\x1f' << event.subject_id << '\x1f' << event.event_kind
              << '\x1f' << event.event_time_ps;
    for (const auto &dependency : event.dependency_event_ids)
        canonical << '\x1e' << dependency;
    return fnv1a(canonical.str(), hash);
}

std::string digest_hex(uint64_t hash) {
    std::ostringstream out;
    out << std::hex << std::setw(16) << std::setfill('0') << hash;
    return out.str();
}

std::string digest_impl(const DesRunConfiguration &configuration,
                        const std::vector<SimulationEventIngressRecord> &events) {
    uint64_t hash = fnv1a(configuration.configuration_digest);
    for (const auto &record : events)
        hash = append_digest(hash, record);
    return digest_hex(hash);
}

DesRunResult fail(const DesRunConfiguration &configuration, DesTermination termination,
                  const std::string &code, const std::string &message, DesCheckpoint checkpoint) {
    DesRunResult result;
    result.result = contract_fail_closed(ErrorCategory::ContractViolation, code, message);
    result.termination = termination;
    result.logical_time_ps = checkpoint.logical_time_ps;
    result.committed_events = checkpoint.committed_events;
    result.committed_event_digest = digest_impl(configuration, result.committed_events);
    result.checkpoint = std::move(checkpoint);
    return result;
}

DesRunResult execute(const DesRunConfiguration &configuration, DesCheckpoint checkpoint,
                     const DesTransitionHandler &handler, const DesCommitObserver &observe = {}) {
    if (configuration.schema_version != kDeterministicDesKernelSchemaVersion ||
        configuration.run_id.empty() || configuration.attempt_id.empty() ||
        configuration.configuration_digest.empty() ||
        configuration.stop_time_ps < configuration.start_time_ps ||
        (configuration.start_boundary != StableSimulationBoundary::Unspecified &&
         configuration.stop_boundary != StableSimulationBoundary::Unspecified &&
         boundary_rank(configuration.stop_boundary) <
             boundary_rank(configuration.start_boundary)) ||
        configuration.max_committed_events == 0 || configuration.max_same_time_commits == 0) {
        return fail(configuration, DesTermination::ContractFailure, "DES_CONFIG_INVALID",
                    "DES run configuration must use the supported schema and frozen identity",
                    std::move(checkpoint));
    }
    if (checkpoint.run_id != configuration.run_id ||
        checkpoint.attempt_id != configuration.attempt_id ||
        checkpoint.configuration_digest != configuration.configuration_digest) {
        return fail(configuration, DesTermination::ContractFailure, "DES_CHECKPOINT_MISMATCH",
                    "checkpoint identity must match the frozen run configuration",
                    std::move(checkpoint));
    }

    if (observe && (configuration.stop_time_ps != UINT64_MAX ||
                    configuration.stop_boundary != StableSimulationBoundary::Unspecified ||
                    configuration.retain_completed_checkpoint))
        return fail(configuration, DesTermination::ContractFailure, "DES_STREAM_BOUNDARY_UNSUPPORTED",
                    "a commit stream cannot provide a resumable boundary", {});
    size_t committed_count = checkpoint.committed_events.size();
    uint64_t stream_hash = fnv1a(configuration.configuration_digest);

    // Never iterate this table for dispatch. One identity, two lifecycle states.
    std::unordered_map<std::string, bool> committed;
    for (const auto &id : checkpoint.completed_event_ids)
        committed.emplace(id, true);
    for (const auto &record : checkpoint.pending_events) {
        if (!valid_event(record) || outside_start_scope(configuration, record) ||
            !committed.emplace(record.event.event_id, false).second) {
            return fail(configuration, DesTermination::ContractFailure,
                        "DES_EVENT_CONTRACT_INVALID",
                        "pending events must be valid and globally unique", std::move(checkpoint));
        }
    }

    std::vector<bool> pending_active(checkpoint.pending_events.size(), true);
    std::vector<size_t> unresolved_dependencies(checkpoint.pending_events.size(), 0);
    std::map<std::string, std::vector<size_t>> dependent_event_indices;
    const auto ready_later = [&](const size_t lhs, const size_t rhs) {
        return event_less_impl(checkpoint.pending_events[rhs], checkpoint.pending_events[lhs]);
    };
    std::priority_queue<size_t, std::vector<size_t>, decltype(ready_later)> ready_events(
        ready_later);
    const auto event_time_later = [&](const size_t lhs, const size_t rhs) {
        return checkpoint.pending_events[lhs].event.event_time_ps >
               checkpoint.pending_events[rhs].event.event_time_ps;
    };
    std::priority_queue<size_t, std::vector<size_t>, decltype(event_time_later)>
        pending_events_by_time(event_time_later);
    const auto index_pending_event = [&](const size_t index) {
        const auto &event = checkpoint.pending_events[index].event;
        pending_events_by_time.push(index);
        size_t unresolved = 0;
        for (const auto &dependency : event.dependency_event_ids) {
            const auto owner = committed.find(dependency);
            if (owner != committed.end() && owner->second) {
                continue;
            }
            ++unresolved;
            dependent_event_indices[dependency].push_back(index);
        }
        unresolved_dependencies[index] = unresolved;
        if (unresolved == 0) {
            ready_events.push(index);
        }
    };
    for (size_t index = 0; index < checkpoint.pending_events.size(); ++index) {
        index_pending_event(index);
    }
    // A slot is reusable only after *both* ready and time queues have released
    // it. Sequence numbers preserve original checkpoint insertion order.
    std::vector<size_t> free_slots;
    std::vector<size_t> insertion_order;
    for (size_t i = 0; i < checkpoint.pending_events.size(); ++i)
        insertion_order.push_back(i);
    size_t serial = insertion_order.size();
    size_t pending_count = checkpoint.pending_events.size();
    const auto compact_pending_events = [&]() {
        std::vector<SimulationEventIngressRecord> remaining;
        remaining.reserve(pending_count);
        std::vector<size_t> live;
        live.reserve(pending_count);
        for (size_t index = 0; index < pending_active.size(); ++index)
            if (pending_active[index])
                live.push_back(index);
        std::sort(live.begin(), live.end(), [&](size_t a, size_t b) {
            return insertion_order[a] < insertion_order[b];
        });
        for (const auto index : live)
            remaining.push_back(std::move(checkpoint.pending_events[index]));
        checkpoint.pending_events = std::move(remaining);
    };
    const auto fail_with_compacted_pending = [&](const DesTermination termination,
                                                  const std::string &code,
                                                  const std::string &message) {
        if (observe) {
            DesRunResult failed;
            failed.result = contract_fail_closed(ErrorCategory::ContractViolation, code, message);
            failed.termination = termination;
            failed.logical_time_ps = checkpoint.logical_time_ps;
            failed.committed_event_digest = digest_hex(stream_hash);
            return failed;
        }
        compact_pending_events();
        return fail(configuration, termination, code, message, std::move(checkpoint));
    };

    uint64_t same_time = 0;
    uint64_t previous_time = checkpoint.logical_time_ps;
    while (pending_count != 0) {
        while (!pending_events_by_time.empty() &&
               !pending_active[pending_events_by_time.top()]) {
            free_slots.push_back(pending_events_by_time.top());
            pending_events_by_time.pop();
        }
        if (!pending_events_by_time.empty() &&
            checkpoint.pending_events[pending_events_by_time.top()].event.event_time_ps <
                checkpoint.logical_time_ps) {
            return fail_with_compacted_pending(DesTermination::ContractFailure,
                                               "DES_EVENT_TIME_REGRESSION",
                                               "pending event precedes committed global time");
        }
        if (ready_events.empty()) {
            return fail_with_compacted_pending(
                DesTermination::DependencyDeadlock, "DES_DEPENDENCY_DEADLOCK",
                "pending events form an unresolved wait graph");
        }
        const size_t next_index = ready_events.top();
        const auto &current = checkpoint.pending_events[next_index];
        if (current.event.event_time_ps < configuration.start_time_ps) {
            return fail_with_compacted_pending(
                DesTermination::ContractFailure, "DES_EVENT_BEFORE_START",
                "pending events before the configured start require a prior checkpoint");
        }
        const bool semantic_stop =
            configuration.stop_boundary != StableSimulationBoundary::Unspecified &&
            current.boundary != StableSimulationBoundary::Unspecified &&
            boundary_rank(current.boundary) > boundary_rank(configuration.stop_boundary);
        if (current.event.event_time_ps > configuration.stop_time_ps || semantic_stop) {
            DesRunResult result;
            result.result = contract_success();
            result.termination = DesTermination::BoundaryReached;
            result.logical_time_ps = checkpoint.logical_time_ps;
            result.committed_events = checkpoint.committed_events;
            result.committed_event_digest = digest_impl(configuration, result.committed_events);
            compact_pending_events();
            result.checkpoint = std::move(checkpoint);
            return result;
        }
        if (committed_count >= configuration.max_committed_events) {
            return fail_with_compacted_pending(DesTermination::EventBudgetExceeded,
                                               "DES_EVENT_BUDGET_EXCEEDED",
                                               "DES event budget was exhausted");
        }
        same_time = current.event.event_time_ps == previous_time ? same_time + 1 : 1;
        previous_time = current.event.event_time_ps;
        if (same_time > configuration.max_same_time_commits) {
            return fail_with_compacted_pending(
                DesTermination::ZeroTimeLoop, "DES_ZERO_TIME_LOOP",
                "too many commits occurred without advancing global time");
        }

        const auto version_it = checkpoint.subject_versions.find(current.event.subject_id);
        const uint64_t version =
            version_it == checkpoint.subject_versions.end() ? 0 : version_it->second;
        DesTransition transition;
        try {
            if (handler)
                transition = handler(current, version);
        } catch (const std::exception &) {
            const DesTermination termination =
                current.event.event_kind == "external_backend_failure"
                    ? DesTermination::ExternalBackendFailure
                    : DesTermination::ModelStall;
            return fail_with_compacted_pending(
                termination, "DES_TRANSITION_EXCEPTION",
                "event transition raised an exception before commit");
        }
        if (!transition.result.succeeded()) {
            DesTermination termination = DesTermination::ModelStall;
            if (transition.failure_kind == DesFailureKind::ExternalBackendFailure ||
                current.event.event_kind == "external_backend_failure")
                termination = DesTermination::ExternalBackendFailure;
            else if (transition.failure_kind == DesFailureKind::CongestionInstability ||
                     current.event.event_kind == "congestion_instability")
                termination = DesTermination::CongestionInstability;
            return fail_with_compacted_pending(termination, "DES_TRANSITION_REJECTED",
                                               "event transition did not commit");
        }
        if (!transition.model_can_progress) {
            return fail_with_compacted_pending(DesTermination::ModelStall, "DES_MODEL_STALL",
                                               "model reported no legal state transition");
        }

        std::set<std::string> emitted_ids;
        for (const auto &emitted : transition.emitted_events) {
            if (!valid_event(emitted) || outside_start_scope(configuration, emitted) ||
                emitted.event.event_time_ps < current.event.event_time_ps ||
                committed.count(emitted.event.event_id) != 0 ||
                !emitted_ids.insert(emitted.event.event_id).second) {
                return fail_with_compacted_pending(
                    DesTermination::ContractFailure, "DES_ATOMIC_COMMIT_REJECTED",
                    "emitted events were not committed; handler-owned state is not rolled back");
            }
        }

        ready_events.pop();
        pending_active[next_index] = false;
        --pending_count;
        checkpoint.logical_time_ps = current.event.event_time_ps;
        checkpoint.subject_versions[current.event.subject_id] = version + 1;
        committed.at(current.event.event_id) = true;
        ++committed_count;
        if (!observe)
            checkpoint.completed_event_ids.push_back(current.event.event_id);
        const auto dependents_it = dependent_event_indices.find(current.event.event_id);
        if (dependents_it != dependent_event_indices.end()) {
            for (const size_t dependent_index : dependents_it->second) {
                if (!pending_active[dependent_index] ||
                    unresolved_dependencies[dependent_index] == 0) {
                    continue;
                }
                --unresolved_dependencies[dependent_index];
                if (unresolved_dependencies[dependent_index] == 0) {
                    ready_events.push(dependent_index);
                }
            }
            dependent_event_indices.erase(dependents_it);
        }
        // The time heap can still refer to this inactive slot. Its scalar timestamp
        // survives the move, while the committed log takes ownership of the payload.
        if (observe) {
            stream_hash = append_digest(stream_hash, current);
            observe(current);
        } else {
            checkpoint.committed_events.push_back(std::move(checkpoint.pending_events[next_index]));
        }
        for (auto &emitted : transition.emitted_events) {
            committed.emplace(emitted.event.event_id, false);
            size_t index = checkpoint.pending_events.size();
            if (free_slots.empty()) {
                checkpoint.pending_events.push_back(std::move(emitted));
                pending_active.push_back(true);
                unresolved_dependencies.push_back(0);
                insertion_order.push_back(serial++);
            } else {
                index = free_slots.back();
                free_slots.pop_back();
                checkpoint.pending_events[index] = std::move(emitted);
                pending_active[index] = true;
                insertion_order[index] = serial++;
            }
            ++pending_count;
            index_pending_event(index);
        }
    }

    DesRunResult result;
    result.result = contract_success();
    result.termination = DesTermination::Completed;
    result.logical_time_ps = checkpoint.logical_time_ps;
    if (observe) {
        result.committed_event_digest = digest_hex(stream_hash);
        return result;
    }
    if (configuration.retain_completed_checkpoint) {
        result.committed_events = checkpoint.committed_events;
        compact_pending_events();
        result.checkpoint = std::move(checkpoint);
    } else {
        result.committed_events = std::move(checkpoint.committed_events);
    }
    result.committed_event_digest = digest_impl(configuration, result.committed_events);
    return result;
}

} // namespace

bool deterministic_des_event_less(const SimulationEventIngressRecord &lhs,
                                  const SimulationEventIngressRecord &rhs) {
    return event_less_impl(lhs, rhs);
}

std::string
deterministic_des_event_digest(const DesRunConfiguration &configuration,
                               const std::vector<SimulationEventIngressRecord> &events) {
    return digest_impl(configuration, events);
}

bool DesRunResult::completed() const noexcept {
    return result.succeeded() && termination == DesTermination::Completed;
}

DesRunResult run_des_stream(const DesRunConfiguration &configuration,
                            const SimulationEventIngressBatch &initial_events,
                            const DesTransitionHandler &handler, const DesCommitObserver &observe) {
    DesCheckpoint checkpoint;
    checkpoint.run_id = configuration.run_id;
    checkpoint.attempt_id = configuration.attempt_id;
    checkpoint.configuration_digest = configuration.configuration_digest;
    checkpoint.logical_time_ps = configuration.start_time_ps;
    if (initial_events.schema_version != kUnifiedEventIngressSchemaVersion) {
        return fail(configuration, DesTermination::ContractFailure,
                    "DES_EVENT_INGRESS_SCHEMA_UNSUPPORTED",
                    "initial event batch uses an unsupported schema", std::move(checkpoint));
    }
    if (initial_events.records.empty()) {
        return fail(configuration, DesTermination::ContractFailure, "DES_EVENT_BATCH_EMPTY",
                    "DES run requires at least one initial event", std::move(checkpoint));
    }
    checkpoint.pending_events = initial_events.records;
    return execute(configuration, std::move(checkpoint), handler, observe);
}

DesRunResult DeterministicDesKernel::run(const DesRunConfiguration &configuration,
                                         const SimulationEventIngressBatch &initial_events,
                                         const DesTransitionHandler &handler) const {
    return run_des_stream(configuration, initial_events, handler, {});
}

DesRunResult DeterministicDesKernel::resume(const DesRunConfiguration &configuration,
                                            const DesCheckpoint &checkpoint,
                                            const DesTransitionHandler &handler) const {
    return execute(configuration, checkpoint, handler);
}

std::string to_string(const DesFailureKind failure_kind) {
    switch (failure_kind) {
    case DesFailureKind::None:
        return "none";
    case DesFailureKind::ModelStall:
        return "model_stall";
    case DesFailureKind::ExternalBackendFailure:
        return "external_backend_failure";
    case DesFailureKind::CongestionInstability:
        return "congestion_instability";
    }
    return "none";
}

std::string to_string(const DesTermination termination) {
    switch (termination) {
    case DesTermination::Completed:
        return "completed";
    case DesTermination::BoundaryReached:
        return "boundary_reached";
    case DesTermination::DependencyDeadlock:
        return "dependency_deadlock";
    case DesTermination::ModelStall:
        return "model_stall";
    case DesTermination::ExternalBackendFailure:
        return "external_backend_failure";
    case DesTermination::CongestionInstability:
        return "congestion_instability";
    case DesTermination::ZeroTimeLoop:
        return "zero_time_loop";
    case DesTermination::EventBudgetExceeded:
        return "event_budget_exceeded";
    case DesTermination::ContractFailure:
        return "contract_failure";
    }
    return "contract_failure";
}

} // namespace Core
} // namespace TileSim
