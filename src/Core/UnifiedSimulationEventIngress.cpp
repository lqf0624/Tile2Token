#include "Core/UnifiedSimulationEventIngress.h"

#include <algorithm>
#include <map>
#include <set>

namespace TileSim {
namespace Core {

namespace {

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

bool event_less(const SimulationEventIngressRecord &lhs, const SimulationEventIngressRecord &rhs) {
    if (lhs.event.event_time_ps != rhs.event.event_time_ps) {
        return lhs.event.event_time_ps < rhs.event.event_time_ps;
    }
    if (origin_priority(lhs.origin) != origin_priority(rhs.origin)) {
        return origin_priority(lhs.origin) < origin_priority(rhs.origin);
    }
    return lhs.event.event_id < rhs.event.event_id;
}

} // namespace

bool SimulationEventLoadResult::succeeded() const noexcept {
    return result.succeeded();
}

SimulationEventLoadResult UnifiedSimulationEventIngress::load(
    const SimulationEventIngressBatch &batch, const uint64_t current_global_time_ps,
    const std::vector<std::string> &completed_event_ids) const noexcept {
    SimulationEventLoadResult loaded;
    if (batch.schema_version != kUnifiedEventIngressSchemaVersion) {
        loaded.result = contract_fail_closed(
            ErrorCategory::UnsupportedFeature, "EVENT_INGRESS_SCHEMA_UNSUPPORTED",
            "unified event ingress schema version is not supported", "$.schema_version");
        return loaded;
    }
    if (batch.records.empty()) {
        loaded.result =
            contract_fail_closed(ErrorCategory::InvalidInput, "EVENT_INGRESS_BATCH_EMPTY",
                                 "event ingress batch must contain records");
        return loaded;
    }

    std::map<std::string, SimulationEventIngressRecord> by_id;
    for (const SimulationEventIngressRecord &record : batch.records) {
        const SimulationEventContract &event = record.event;
        if (event.header.schema_version != kPlatformContractSchemaVersion ||
            event.header.contract_kind != "simulation_event" || event.event_id.empty() ||
            event.header.object_id != event.event_id || event.subject_id.empty() ||
            event.event_kind.empty()) {
            loaded.result = contract_fail_closed(
                ErrorCategory::ContractViolation, "EVENT_INGRESS_CONTRACT_INVALID",
                "event must use the platform schema and declare matching identity, subject, and "
                "kind",
                event.event_id);
            return loaded;
        }
        if (event.event_time_ps < current_global_time_ps) {
            loaded.result = contract_fail_closed(
                ErrorCategory::ContractViolation, "EVENT_INGRESS_TIME_REGRESSION",
                "event time cannot precede the current global simulation time", event.event_id);
            return loaded;
        }
        if (!by_id.emplace(event.event_id, record).second) {
            loaded.result = contract_fail_closed(
                ErrorCategory::ContractViolation, "EVENT_INGRESS_ID_DUPLICATED",
                "event id must be unique within the ingress batch", event.event_id);
            return loaded;
        }
    }

    const std::set<std::string> externally_completed(completed_event_ids.begin(),
                                                     completed_event_ids.end());
    for (const auto &[event_id, record] : by_id) {
        (void)record;
        if (externally_completed.find(event_id) != externally_completed.end()) {
            loaded.result = contract_fail_closed(
                ErrorCategory::ContractViolation, "EVENT_INGRESS_ALREADY_COMPLETED",
                "an externally completed event cannot be submitted again", event_id);
            loaded.ordered_records.clear();
            return loaded;
        }
    }
    for (const auto &[event_id, record] : by_id) {
        for (const std::string &dependency_id : record.event.dependency_event_ids) {
            const auto dependency = by_id.find(dependency_id);
            if (dependency == by_id.end()) {
                if (externally_completed.find(dependency_id) == externally_completed.end()) {
                    loaded.result = contract_fail_closed(
                        ErrorCategory::ContractViolation, "EVENT_INGRESS_DEPENDENCY_MISSING",
                        "event dependency must be in the batch or explicitly completed",
                        dependency_id);
                    return loaded;
                }
                continue;
            }
            if (dependency->second.event.event_time_ps > record.event.event_time_ps) {
                loaded.result = contract_fail_closed(
                    ErrorCategory::ContractViolation, "EVENT_INGRESS_DEPENDENCY_TIME_INVALID",
                    "dependency event cannot occur after its dependent event", event_id);
                return loaded;
            }
        }
    }

    std::set<std::string> completed = externally_completed;
    std::set<std::string> emitted;
    loaded.ordered_records.reserve(batch.records.size());
    while (loaded.ordered_records.size() < batch.records.size()) {
        std::vector<SimulationEventIngressRecord> ready;
        for (const auto &[event_id, record] : by_id) {
            if (emitted.find(event_id) != emitted.end()) {
                continue;
            }
            bool dependencies_completed = true;
            for (const std::string &dependency : record.event.dependency_event_ids) {
                if (completed.find(dependency) == completed.end()) {
                    dependencies_completed = false;
                    break;
                }
            }
            if (dependencies_completed) {
                ready.push_back(record);
            }
        }
        if (ready.empty()) {
            loaded.result = contract_fail_closed(ErrorCategory::ContractViolation,
                                                 "EVENT_INGRESS_DEPENDENCY_CYCLE",
                                                 "event dependency graph must be acyclic");
            loaded.ordered_records.clear();
            return loaded;
        }
        std::sort(ready.begin(), ready.end(), event_less);
        const SimulationEventIngressRecord &next = ready.front();
        loaded.ordered_records.push_back(next);
        emitted.insert(next.event.event_id);
        completed.insert(next.event.event_id);
    }

    loaded.first_event_time_ps = loaded.ordered_records.front().event.event_time_ps;
    loaded.last_event_time_ps = loaded.first_event_time_ps;
    for (const SimulationEventIngressRecord &record : loaded.ordered_records) {
        loaded.first_event_time_ps =
            std::min(loaded.first_event_time_ps, record.event.event_time_ps);
        loaded.last_event_time_ps = std::max(loaded.last_event_time_ps, record.event.event_time_ps);
    }
    loaded.result = contract_success();
    return loaded;
}

std::string to_string(const StableSimulationBoundary boundary) {
    switch (boundary) {
    case StableSimulationBoundary::Unspecified:
        return "unspecified";
    case StableSimulationBoundary::Request:
        return "request";
    case StableSimulationBoundary::InferenceEngineState:
        return "inference_engine_state";
    case StableSimulationBoundary::ModelExecutionCall:
        return "model_execution_call";
    case StableSimulationBoundary::ExecutionFragment:
        return "execution_fragment";
    case StableSimulationBoundary::ResourceOperation:
        return "resource_operation";
    case StableSimulationBoundary::CommunicationDemand:
        return "communication_demand";
    }
    return "unspecified";
}

std::string to_string(const SimulationEventOrigin origin) {
    switch (origin) {
    case SimulationEventOrigin::InferenceRuntime:
        return "inference_runtime";
    case SimulationEventOrigin::ExecutionSemantics:
        return "execution_semantics";
    case SimulationEventOrigin::KvCacheModel:
        return "kv_cache_model";
    case SimulationEventOrigin::DevicePerformanceModel:
        return "device_performance_model";
    case SimulationEventOrigin::CollectiveSemantics:
        return "collective_semantics";
    case SimulationEventOrigin::NetworkHardwareResources:
        return "network_hardware_resources";
    }
    return "unknown";
}

} // namespace Core
} // namespace TileSim
