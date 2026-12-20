#ifndef TILESIM_CORE_RESOURCE_SEMANTIC_TYPES_H
#define TILESIM_CORE_RESOURCE_SEMANTIC_TYPES_H

#include "Core/PlatformContracts.h"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace TileSim {
namespace Core {

enum class ResourceFeedbackKind {
    OperationCompleted,
    KvPressureChanged,
    DataReady,
    PdHandoffReady,
    CollectiveCompleted,
    ModelExecutionCallCompleted,
    NetworkBackpressureChanged
};

std::string to_string(ResourceFeedbackKind kind);

struct ResourceOperationRecord {
    ResourceOperationContract contract;
    StateOwner owner = StateOwner::DevicePerformanceModel;
    std::string operation_kind;
    std::string state;
    uint64_t start_time_ps = 0;
    uint64_t completion_time_ps = 0;
    std::vector<std::string> dependency_operation_ids;
    // Physical KV page lineage for resource-level attribution and replay.
    std::vector<std::string> page_ids;
    std::map<std::string, std::string> attributes;
};

struct NetworkDemandRecord {
    // Exclusive data owner, separate from the shared model-call resource owner.
    std::string data_request_id;
    CommunicationDemandContract contract;
    std::string source_module;
    uint64_t earliest_ready_time_ps = 0;
    std::string order_domain;
    std::string synchronization_scope;
    std::string completion_condition;
    std::vector<std::string> dependency_demand_ids;
    // Normalized network-profile matching keys.  These are semantic facts
    // produced by the collective/KV resource owners, not inferred from the
    // physical path selected by the fabric backend.
    std::string collective_type;
    std::string algorithm_hint;
    bool concurrent_streams = false;
    uint64_t concurrent_flow_count = 1;
    uint64_t collective_rounds = 1;
    bool kv_handoff = false;
    std::string transfer_purpose;
    std::string pd_handoff_id;
    std::string disaggregation_group_id;
    std::vector<std::string> page_ids;
    std::string source_rank_id, destination_rank_id;
    std::string source_device_id, destination_device_id;
    std::string source_device_profile_id, destination_device_profile_id;
    std::vector<std::string> whole_group;
};

struct ResourceFeedback {
    ResourceFeedbackKind kind = ResourceFeedbackKind::OperationCompleted;
    std::string request_id;
    std::string fragment_id;
    std::string model_execution_call_id;
    std::string subject_id;
    uint64_t event_time_ps = 0;
    bool pressure_active = false;
    std::string reason;
    // Explicit lineage fields.  subject_id remains a compatibility alias for
    // older consumers, while these fields make the causal source parseable.
    std::string resource_operation_id;
    std::string network_demand_id;
    std::string feedback_id;
    std::string feedback_domain;
    std::string batch_id;
    std::string iteration_id;
    std::string source_rank_id, destination_rank_id;
    std::string source_device_id, destination_device_id;
    std::string transfer_purpose, pd_handoff_id, disaggregation_group_id;
    std::vector<std::string> page_ids;
};

// Fill compatibility aliases and reject feedback that cannot be attached to
// the request-level causal chain.  The helper is intentionally independent of
// physical resource state so every resource owner can use the same contract.
ContractResult normalize_resource_feedback(ResourceFeedback &feedback);
ContractResult validate_resource_feedback(const ResourceFeedback &feedback);

struct ResourceInvariantReport {
    ContractResult result;
    uint64_t owned_object_count = 0;
    uint64_t live_bytes = 0;
    uint64_t emitted_network_bytes = 0;

    bool succeeded() const noexcept {
        return result.succeeded();
    }
};

} // namespace Core
} // namespace TileSim

#endif // TILESIM_CORE_RESOURCE_SEMANTIC_TYPES_H
