#ifndef TILESIM_CORE_AGENT_ORCHESTRATION_H
#define TILESIM_CORE_AGENT_ORCHESTRATION_H

#include "Core/WindTunnel.h"

#include <string>
#include <vector>

namespace TileSim {
namespace Core {

inline constexpr const char *kStructuredAgentIntentSchemaVersion =
    "tilesim.agent.structured_intent.v1alpha1";
inline constexpr const char *kAgentOrchestrationReportSchemaVersion =
    "tilesim.agent.orchestration_report.v1alpha1";

struct StructuredAgentIntent {
    std::string schema_version = kStructuredAgentIntentSchemaVersion;
    std::string intent_id;
    std::string action;
    std::string mode;
    std::string from_subsystem;
    std::string to_subsystem;
    std::string trace_path;
    std::string topology_path;
    std::string trace_kind;
    std::string source_mode;
    std::string calibration_level;
    std::string allowed_claim_scope;
    std::string fidelity_policy;
    std::vector<std::string> artifact_queries;
};

struct AgentToolCallRecord {
    uint64_t sequence = 0;
    std::string tool_name;
    std::string status;
    std::string input_digest;
    std::string output_reference;
};

struct AgentArtifactQueryResult {
    std::string artifact_id;
    std::string state;
    std::string payload_digest;
};

struct AgentOrchestrationReport {
    std::string schema_version = kAgentOrchestrationReportSchemaVersion;
    std::string intent_id;
    std::string status;
    std::string run_instance_id;
    std::string frozen_configuration_digest;
    std::string simulation_result_status;
    std::string simulation_result_digest;
    std::vector<AgentToolCallRecord> tool_calls;
    std::vector<AgentArtifactQueryResult> artifact_results;
    std::vector<ContractError> errors;
};

AgentOrchestrationReport orchestrate_agent_intent_file(const std::string &path) noexcept;
std::string to_json(const AgentOrchestrationReport &report);

} // namespace Core
} // namespace TileSim

#endif // TILESIM_CORE_AGENT_ORCHESTRATION_H
