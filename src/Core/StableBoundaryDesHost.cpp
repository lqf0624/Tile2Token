#include "Core/StableBoundaryDesHost.h"

#include <algorithm>
#include <set>

namespace TileSim {
namespace Core {
namespace {

int rank(const StableSimulationBoundary boundary) {
    return static_cast<int>(boundary);
}

BoundaryResultScope scope_for(const StableBoundaryDeclaration &declaration) {
    BoundaryResultScope scope;
    const int start = rank(declaration.start_boundary);
    const int stop = rank(declaration.stop_boundary);
    scope.network_results_allowed = stop >= rank(StableSimulationBoundary::CommunicationDemand);
    scope.resource_results_allowed = start <= rank(StableSimulationBoundary::ResourceOperation) &&
                                     stop >= rank(StableSimulationBoundary::ResourceOperation);
    scope.execution_fragment_results_allowed =
        start <= rank(StableSimulationBoundary::ExecutionFragment) &&
        stop >= rank(StableSimulationBoundary::ExecutionFragment);
    scope.model_call_completion_allowed =
        start <= rank(StableSimulationBoundary::ModelExecutionCall) &&
        stop >= rank(StableSimulationBoundary::ModelExecutionCall);
    scope.request_metrics_allowed =
        declaration.start_boundary == StableSimulationBoundary::Request &&
        declaration.stop_boundary == StableSimulationBoundary::CommunicationDemand &&
        declaration.request_metric_inputs_complete;
    scope.claim_scope = scope.request_metrics_allowed ? "synthetic_end_to_end_consistency"
                                                      : "boundary_scoped_functional_execution";
    return scope;
}

ContractResult invalid(const std::string &code, const std::string &message,
                       const std::string &field = {}) {
    return contract_fail_closed(ErrorCategory::ContractViolation, code, message, field);
}

} // namespace

bool StableBoundaryLoadResult::succeeded() const noexcept {
    return result.succeeded();
}

StableBoundaryLoadResult
StableBoundaryLoader::load(const DesRunConfiguration &configuration,
                           const StableBoundaryDeclaration &declaration) const {
    StableBoundaryLoadResult loaded;
    loaded.result_scope = scope_for(declaration);
    loaded.checkpoint.run_id = configuration.run_id;
    loaded.checkpoint.attempt_id = configuration.attempt_id;
    loaded.checkpoint.configuration_digest = configuration.configuration_digest;
    loaded.checkpoint.logical_time_ps = declaration.start_time_ps;

    if (declaration.schema_version != kStableBoundaryDeclarationSchemaVersion ||
        declaration.start_boundary == StableSimulationBoundary::Unspecified ||
        declaration.stop_boundary == StableSimulationBoundary::Unspecified) {
        loaded.result = invalid("BOUNDARY_SCHEMA_OR_KIND_INVALID",
                                "boundary declaration must use the supported schema and kinds");
        return loaded;
    }
    if (rank(declaration.stop_boundary) < rank(declaration.start_boundary) ||
        declaration.stop_time_ps < declaration.start_time_ps) {
        loaded.result = invalid("BOUNDARY_ORDER_INVALID",
                                "stop boundary and time must be downstream of the start");
        return loaded;
    }
    if (declaration.active_object_ids.empty() || declaration.readonly_fact_ids.empty() ||
        declaration.static_reference_ids.empty() || declaration.performance_profile_ids.empty() ||
        declaration.active_modules.empty() || declaration.initial_events.records.empty()) {
        loaded.result =
            invalid("BOUNDARY_STATE_INCOMPLETE", "active objects, facts, references, profiles, "
                                                 "modules, and initial events are required");
        return loaded;
    }
    if (declaration.start_mode != BoundaryStartMode::IdleResources &&
        declaration.history_state_ids.empty()) {
        loaded.result = invalid("BOUNDARY_HISTORY_STATE_MISSING",
                                "snapshot and prewarmed starts require history-sensitive state");
        return loaded;
    }
    // IDs are provenance references, not serialized module-private state. Until
    // a physical-state importer exists, accepting them would silently cold-start
    // a supposedly prewarmed or continuing run.
    if (declaration.start_mode != BoundaryStartMode::IdleResources) {
        loaded.result = invalid("BOUNDARY_PHYSICAL_HISTORY_UNSUPPORTED",
                                "history IDs do not restore KV residency, in-flight transfers, "
                                "device occupancy or runtime controller state");
        return loaded;
    }
    const std::set<std::string> active(declaration.active_object_ids.begin(),
                                       declaration.active_object_ids.end());
    const std::set<std::string> modules(declaration.active_modules.begin(),
                                        declaration.active_modules.end());
    if (active.size() != declaration.active_object_ids.size() ||
        modules.size() != declaration.active_modules.size()) {
        loaded.result = invalid("BOUNDARY_IDENTITY_DUPLICATED",
                                "active objects and active modules must be unique");
        return loaded;
    }
    for (const auto &object_id : active) {
        const auto route = declaration.completion_routes.find(object_id);
        if (route == declaration.completion_routes.end() || route->second.empty()) {
            loaded.result =
                invalid("BOUNDARY_COMPLETION_ROUTE_MISSING",
                        "every active object requires a completion receiver", object_id);
            return loaded;
        }
    }
    for (const auto &record : declaration.initial_events.records) {
        if (active.count(record.event.subject_id) == 0 ||
            record.boundary == StableSimulationBoundary::Unspecified ||
            rank(record.boundary) < rank(declaration.start_boundary) ||
            record.event.event_time_ps < declaration.start_time_ps) {
            loaded.result = invalid(
                "BOUNDARY_EVENT_OUT_OF_SCOPE",
                "initial events must target active objects at or below the boundary and time",
                record.event.event_id);
            return loaded;
        }
    }
    UnifiedSimulationEventIngress ingress;
    const auto ordered = ingress.load(declaration.initial_events, declaration.start_time_ps,
                                      declaration.completed_dependency_ids);
    if (!ordered.succeeded()) {
        loaded.result = ordered.result;
        return loaded;
    }
    loaded.checkpoint.pending_events = ordered.ordered_records;
    loaded.checkpoint.completed_event_ids = declaration.completed_dependency_ids;
    for (const auto &object_id : active)
        loaded.checkpoint.subject_versions[object_id] = 0;
    loaded.result = contract_success();
    return loaded;
}

StableBoundaryRunResult StableBoundaryDesHost::run(const DesRunConfiguration &configuration,
                                                   const StableBoundaryDeclaration &declaration,
                                                   const DesTransitionHandler &handler) const {
    StableBoundaryRunResult result;
    const auto loaded = StableBoundaryLoader().load(configuration, declaration);
    result.result_scope = loaded.result_scope;
    if (!loaded.succeeded()) {
        result.result = loaded.result;
        result.des_result.result = loaded.result;
        result.des_result.termination = DesTermination::ContractFailure;
        return result;
    }
    DesRunConfiguration frozen = configuration;
    frozen.start_time_ps = declaration.start_time_ps;
    frozen.stop_time_ps = declaration.stop_time_ps;
    frozen.start_boundary = declaration.start_boundary;
    frozen.stop_boundary = declaration.stop_boundary;
    DesTransitionHandler boundary_scoped_handler;
    if (handler) {
        const std::set<std::string> active(declaration.active_object_ids.begin(),
                                           declaration.active_object_ids.end());
        boundary_scoped_handler = [handler, active](const SimulationEventIngressRecord &current,
                                                    const uint64_t subject_version) {
            DesTransition transition = handler(current, subject_version);
            if (!transition.result.succeeded())
                return transition;
            for (const auto &emitted : transition.emitted_events) {
                if (active.count(emitted.event.subject_id) != 0)
                    continue;
                transition.result =
                    invalid("BOUNDARY_EMITTED_SUBJECT_OUT_OF_SCOPE",
                            "emitted events must target objects declared active at the boundary",
                            emitted.event.subject_id);
                break;
            }
            return transition;
        };
    }
    result.des_result =
        DeterministicDesKernel().resume(frozen, loaded.checkpoint, boundary_scoped_handler);
    result.result = result.des_result.result;
    return result;
}

std::string to_string(const BoundaryStartMode mode) {
    switch (mode) {
    case BoundaryStartMode::SnapshotContinuation:
        return "snapshot_continuation";
    case BoundaryStartMode::IdleResources:
        return "idle_resources";
    case BoundaryStartMode::Prewarmed:
        return "prewarmed";
    }
    return "idle_resources";
}

} // namespace Core
} // namespace TileSim
