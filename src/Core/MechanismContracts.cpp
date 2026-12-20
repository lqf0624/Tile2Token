#include "Core/MechanismContracts.h"

#include <algorithm>
#include <map>
#include <set>

namespace TileSim {
namespace Core {

namespace {

void append(ContractResult &target, const ContractResult &source) {
    if (source.succeeded()) {
        return;
    }
    target.status = ResultStatus::Failed;
    target.errors.insert(target.errors.end(), source.errors.begin(), source.errors.end());
}

void error(ContractResult &result, const std::string &code, const std::string &message,
           const std::string &field) {
    result.status = ResultStatus::Failed;
    result.errors.push_back({ErrorCategory::ContractViolation, code, message, field, false});
}

std::string target_key(const MechanismWritableTarget &target) {
    return to_string(target.domain) + ":" + target.field;
}

bool relates_pair(const MechanismRelationship &relationship, const std::string &left,
                  const std::string &right) {
    return (relationship.left_mechanism_id == left && relationship.right_mechanism_id == right) ||
           (relationship.left_mechanism_id == right && relationship.right_mechanism_id == left);
}

MechanismDefinition path_selection() {
    MechanismDefinition definition;
    definition.mechanism_id = "s6.reference.path_selection";
    definition.mechanism_version = "1.0.0";
    definition.minimum_fidelity = FidelityTier::Analytical;
    definition.triggers = {"communication_demand_ready", "topology_changed"};
    definition.readable_state = {"topology.links", "link.admin_state", "demand.endpoints"};
    definition.internal_state = {"candidate_paths", "path_costs"};
    definition.actions = {"enumerate_legal_paths", "select_minimum_cost_path"};
    definition.writable_targets = {
        {TargetStateDomain::NetworkResources, "selected_path", MechanismWriteMode::Exclusive}};
    definition.invariants = {"selected_path_connects_source_and_destination",
                             "selected_path_contains_only_enabled_links"};
    definition.stop_conditions = {"one_legal_path_selected", "no_legal_path_fail_closed"};
    return definition;
}

MechanismDefinition queue_scheduling() {
    MechanismDefinition definition;
    definition.mechanism_id = "s6.reference.queue_scheduling";
    definition.mechanism_version = "1.0.0";
    definition.minimum_fidelity = FidelityTier::DES;
    definition.triggers = {"queue_nonempty", "service_slot_available"};
    definition.readable_state = {"vc.queue_heads", "vc.qos", "arbiter.cursor"};
    definition.internal_state = {"round_robin_cursor"};
    definition.actions = {"select_eligible_virtual_channel", "issue_one_flit"};
    definition.writable_targets = {
        {TargetStateDomain::NetworkResources, "arbitration_grant", MechanismWriteMode::Exclusive}};
    definition.invariants = {"at_most_one_grant_per_link_cycle", "empty_queue_never_granted"};
    definition.stop_conditions = {"grant_issued", "no_eligible_queue"};
    return definition;
}

MechanismDefinition credit_flow_control() {
    MechanismDefinition definition;
    definition.mechanism_id = "s6.reference.credit_flow_control";
    definition.mechanism_version = "1.0.0";
    definition.minimum_fidelity = FidelityTier::Cycle;
    definition.triggers = {"flit_grant", "downstream_flit_released"};
    definition.readable_state = {"vc.available_credits", "receive_buffer.capacity"};
    definition.internal_state = {"per_vc_credit_counters"};
    definition.actions = {"consume_credit", "return_credit", "stall_when_zero"};
    definition.writable_targets = {
        {TargetStateDomain::NetworkResources, "credit_counters", MechanismWriteMode::Exclusive},
        {TargetStateDomain::NetworkResources, "stall_evidence", MechanismWriteMode::Merge}};
    definition.invariants = {"credits_never_negative", "consumed_credits_equal_returned_at_drain"};
    definition.stop_conditions = {"flit_admitted_or_stalled", "drain_credit_balance_closed"};
    return definition;
}

MechanismDefinition reliable_transport() {
    MechanismDefinition definition;
    definition.mechanism_id = "s6.reference.reliable_transport";
    definition.mechanism_version = "1.0.0";
    definition.minimum_fidelity = FidelityTier::DES;
    definition.triggers = {"packet_loss", "ack_timeout", "transfer_complete"};
    definition.readable_state = {"packet.attempt", "ack_state", "retry_budget"};
    definition.internal_state = {"outstanding_packets", "retry_counters"};
    definition.actions = {"schedule_retransmission", "complete_after_ack"};
    definition.writable_targets = {
        {TargetStateDomain::NetworkResources, "retry_events", MechanismWriteMode::Merge},
        {TargetStateDomain::ExecutionProgress, "transfer_completion",
         MechanismWriteMode::Exclusive}};
    definition.invariants = {"completion_requires_ack_or_declared_reliable_link",
                             "retry_count_never_exceeds_budget"};
    definition.stop_conditions = {"transfer_acknowledged", "retry_budget_exhausted_fail_closed"};
    return definition;
}

} // namespace

ContractResult validate_mechanism_definition(const MechanismDefinition &definition) {
    ContractResult result = contract_success();
    if (definition.schema_version != kMechanismContractSchemaVersion) {
        error(result, "MECHANISM_SCHEMA_UNSUPPORTED",
              "mechanism definition schema version is unsupported", "schema_version");
    }
    if (definition.mechanism_id.empty() || definition.mechanism_version.empty()) {
        error(result, "MECHANISM_IDENTITY_MISSING",
              "mechanism id and semantic version are required", "mechanism_id");
    }
    if (definition.triggers.empty() || definition.readable_state.empty() ||
        definition.internal_state.empty() || definition.actions.empty() ||
        definition.writable_targets.empty() || definition.invariants.empty() ||
        definition.stop_conditions.empty()) {
        error(result, "MECHANISM_SURFACE_INCOMPLETE",
              "triggers, state, actions, targets, invariants, and stop conditions are required",
              "mechanism_definition");
    }
    for (const auto &target : definition.writable_targets) {
        if (target.field.empty() || target.mode == MechanismWriteMode::Observe) {
            error(result, "MECHANISM_WRITABLE_TARGET_INVALID",
                  "writable targets require a field and merge or exclusive mode",
                  "writable_targets");
            break;
        }
        if (state_owner(target.domain) != StateOwner::NetworkHardwareResources &&
            definition.owner_subsystem == SubsystemId::S6 &&
            target.domain != TargetStateDomain::ExecutionProgress) {
            error(result, "MECHANISM_WRITE_OWNERSHIP_VIOLATION",
                  "S6 mechanisms may write network resources or declared completion progress only",
                  "writable_targets");
            break;
        }
    }
    return result;
}

ContractResult
validate_mechanism_composition(const std::vector<MechanismDefinition> &definitions,
                               const std::vector<MechanismRelationship> &relationships) {
    ContractResult result = contract_success();
    std::map<std::string, const MechanismDefinition *> by_id;
    for (const auto &definition : definitions) {
        append(result, validate_mechanism_definition(definition));
        if (!by_id.emplace(definition.mechanism_id, &definition).second) {
            error(result, "MECHANISM_ID_DUPLICATED", "mechanism ids must be unique",
                  "mechanism_id");
        }
    }
    std::map<std::string, MechanismRelationship> relationships_by_pair;
    std::map<std::string, std::set<std::string>> ordered_edges;
    for (const auto &relationship : relationships) {
        if (by_id.count(relationship.left_mechanism_id) == 0 ||
            by_id.count(relationship.right_mechanism_id) == 0) {
            error(result, "MECHANISM_RELATIONSHIP_ENDPOINT_MISSING",
                  "relationship endpoints must reference declared mechanisms", "relationships");
        }
        if (relationship.left_mechanism_id == relationship.right_mechanism_id) {
            error(result, "MECHANISM_RELATIONSHIP_SELF_REFERENCE",
                  "a mechanism relationship cannot reference itself", "relationships");
            continue;
        }
        const std::string low =
            std::min(relationship.left_mechanism_id, relationship.right_mechanism_id);
        const std::string high =
            std::max(relationship.left_mechanism_id, relationship.right_mechanism_id);
        std::string pair_key = low;
        pair_key.push_back('\n');
        pair_key.append(high);
        pair_key.push_back('\n');
        pair_key.append(relationship.shared_target);
        const auto prior = relationships_by_pair.find(pair_key);
        if (prior != relationships_by_pair.end()) {
            const bool exact_duplicate =
                prior->second.left_mechanism_id == relationship.left_mechanism_id &&
                prior->second.right_mechanism_id == relationship.right_mechanism_id &&
                prior->second.kind == relationship.kind &&
                prior->second.shared_target == relationship.shared_target;
            error(result,
                  exact_duplicate ? "MECHANISM_RELATIONSHIP_DUPLICATED"
                                  : "MECHANISM_RELATIONSHIP_CONTRADICTORY",
                  exact_duplicate ? "duplicate mechanism relationships are forbidden"
                                  : "one mechanism pair and target cannot have contradictory "
                                    "relationship semantics",
                  "relationships");
        } else {
            relationships_by_pair.emplace(pair_key, relationship);
        }
        if (relationship.kind == MechanismRelationshipKind::Ordered &&
            by_id.count(relationship.left_mechanism_id) != 0 &&
            by_id.count(relationship.right_mechanism_id) != 0) {
            ordered_edges[relationship.left_mechanism_id].insert(relationship.right_mechanism_id);
        }
        if (relationship.kind == MechanismRelationshipKind::StructurallyIncompatible) {
            error(result, "MECHANISM_COMPOSITION_STRUCTURALLY_INCOMPATIBLE",
                  relationship.reason.empty() ? "mechanisms are structurally incompatible"
                                              : relationship.reason,
                  "relationships");
        }
    }

    std::map<std::string, std::size_t> indegree;
    for (const auto &[mechanism_id, unused] : by_id) {
        static_cast<void>(unused);
        indegree[mechanism_id] = 0;
    }
    for (const auto &[source, destinations] : ordered_edges) {
        static_cast<void>(source);
        for (const auto &destination : destinations) {
            ++indegree[destination];
        }
    }
    std::vector<std::string> ready;
    for (const auto &[mechanism_id, degree] : indegree) {
        if (degree == 0) {
            ready.push_back(mechanism_id);
        }
    }
    std::size_t visited = 0;
    while (!ready.empty()) {
        const std::string current = ready.back();
        ready.pop_back();
        ++visited;
        for (const auto &destination : ordered_edges[current]) {
            if (--indegree[destination] == 0) {
                ready.push_back(destination);
            }
        }
    }
    if (visited != by_id.size()) {
        error(result, "MECHANISM_ORDERED_RELATIONSHIP_CYCLE",
              "ordered relationships are directed left-to-right and must form an acyclic graph",
              "relationships");
    }

    for (std::size_t left = 0; left < definitions.size(); ++left) {
        for (std::size_t right = left + 1; right < definitions.size(); ++right) {
            for (const auto &left_target : definitions[left].writable_targets) {
                for (const auto &right_target : definitions[right].writable_targets) {
                    if (target_key(left_target) != target_key(right_target)) {
                        continue;
                    }
                    auto relationship = std::find_if(
                        relationships.begin(), relationships.end(), [&](const auto &candidate) {
                            return relates_pair(candidate, definitions[left].mechanism_id,
                                                definitions[right].mechanism_id) &&
                                   candidate.shared_target == target_key(left_target);
                        });
                    if (relationship == relationships.end()) {
                        relationship = std::find_if(
                            relationships.begin(), relationships.end(), [&](const auto &candidate) {
                                return relates_pair(candidate, definitions[left].mechanism_id,
                                                    definitions[right].mechanism_id) &&
                                       candidate.shared_target.empty();
                            });
                    }
                    if (relationship == relationships.end()) {
                        error(result, "MECHANISM_SHARED_WRITE_UNRESOLVED",
                              "overlapping writable targets require an explicit relationship",
                              left_target.field);
                        continue;
                    }
                    if (relationship->kind == MechanismRelationshipKind::Independent) {
                        error(result, "MECHANISM_SHARED_WRITE_RELATIONSHIP_INVALID",
                              "independent mechanisms cannot resolve an overlapping writable "
                              "target",
                              left_target.field);
                    }
                    const bool both_merge = left_target.mode == MechanismWriteMode::Merge &&
                                            right_target.mode == MechanismWriteMode::Merge;
                    if (relationship->kind == MechanismRelationshipKind::MergedWrite &&
                        !both_merge) {
                        error(result, "MECHANISM_MERGED_WRITE_MODE_INVALID",
                              "merged-write relationships require merge mode on both writers",
                              left_target.field);
                    }
                    if ((left_target.mode == MechanismWriteMode::Exclusive ||
                         right_target.mode == MechanismWriteMode::Exclusive) &&
                        relationship->kind != MechanismRelationshipKind::Ordered &&
                        relationship->kind != MechanismRelationshipKind::ExclusiveWrite) {
                        error(
                            result, "MECHANISM_EXCLUSIVE_WRITE_CONFLICT",
                            "exclusive writers require ordered or explicitly exclusive composition",
                            left_target.field);
                    }
                }
            }
        }
    }
    return result;
}

std::vector<MechanismDefinition> reference_s6_mechanisms() {
    return {path_selection(), queue_scheduling(), credit_flow_control(), reliable_transport()};
}

std::vector<MechanismRelationship> reference_s6_mechanism_relationships() {
    return {
        {"s6.reference.path_selection", "s6.reference.queue_scheduling",
         MechanismRelationshipKind::Ordered, "", "path selection precedes queue service"},
        {"s6.reference.queue_scheduling", "s6.reference.credit_flow_control",
         MechanismRelationshipKind::Ordered, "", "grant eligibility reads credit state"},
        {"s6.reference.credit_flow_control", "s6.reference.reliable_transport",
         MechanismRelationshipKind::Independent, "",
         "credit safety and retry semantics are orthogonal"},
        {"s6.reference.path_selection", "s6.reference.reliable_transport",
         MechanismRelationshipKind::Independent, "", "reliability consumes the selected path"},
    };
}

std::string to_string(const MechanismWriteMode mode) {
    switch (mode) {
    case MechanismWriteMode::Observe:
        return "observe";
    case MechanismWriteMode::Merge:
        return "merge";
    case MechanismWriteMode::Exclusive:
        return "exclusive";
    }
    return "observe";
}

std::string to_string(const MechanismRelationshipKind kind) {
    switch (kind) {
    case MechanismRelationshipKind::Independent:
        return "independent";
    case MechanismRelationshipKind::Ordered:
        return "ordered";
    case MechanismRelationshipKind::MergedWrite:
        return "merged_write";
    case MechanismRelationshipKind::ExclusiveWrite:
        return "exclusive_write";
    case MechanismRelationshipKind::StructurallyIncompatible:
        return "structurally_incompatible";
    }
    return "independent";
}

} // namespace Core
} // namespace TileSim
