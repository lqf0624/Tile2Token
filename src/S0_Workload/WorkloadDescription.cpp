#include "S0_Workload/WorkloadDescription.h"

#include "Core/JsonValue.h"
#include "Core/TextSupport.h"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <iomanip>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

namespace TileSim {
namespace Workload {

namespace {

using TileSim::Core::JsonArray;
using TileSim::Core::JsonObject;
using TileSim::Core::JsonValue;

class DescriptionParseError : public std::runtime_error {
  public:
    DescriptionParseError(std::string code, const std::string &message, std::string field_path)
        : std::runtime_error(message), code_(std::move(code)), field_path_(std::move(field_path)) {}

    const std::string &code() const noexcept {
        return code_;
    }
    const std::string &field_path() const noexcept {
        return field_path_;
    }

  private:
    std::string code_;
    std::string field_path_;
};

[[noreturn]] void fail_parse(const std::string &code, const std::string &message,
                             const std::string &field_path) {
    throw DescriptionParseError(code, message, field_path);
}

const JsonValue *require_value(const JsonObject &object, const std::string &key,
                               const std::string &field_path) {
    const auto found = object.find(key);
    if (found == object.end()) {
        fail_parse("WDL_REQUIRED_FIELD_MISSING", "required field is missing", field_path);
    }
    return &found->second;
}

void reject_unknown_fields(const JsonObject &object,
                           const std::initializer_list<const char *> allowed_fields,
                           const std::string &field_path) {
    std::unordered_set<std::string> allowed;
    for (const char *field : allowed_fields) {
        allowed.emplace(field);
    }
    for (const auto &[field, value] : object) {
        (void)value;
        if (allowed.find(field) == allowed.end()) {
            std::string unknown_path = field_path;
            unknown_path += ".";
            unknown_path += field;
            fail_parse("WDL_UNKNOWN_FIELD", "field is not defined by the schema", unknown_path);
        }
    }
}

const JsonObject &require_object(const JsonObject &object, const std::string &key,
                                 const std::string &field_path) {
    const JsonValue *value = require_value(object, key, field_path);
    if (!value->is_object()) {
        fail_parse("WDL_TYPE_MISMATCH", "field must be an object", field_path);
    }
    return value->as_object();
}

std::string require_string(const JsonObject &object, const std::string &key,
                           const std::string &field_path) {
    const JsonValue *value = require_value(object, key, field_path);
    if (!value->is_string()) {
        fail_parse("WDL_TYPE_MISMATCH", "field must be a string", field_path);
    }
    return value->as_string();
}

bool require_bool(const JsonObject &object, const std::string &key, const std::string &field_path) {
    const JsonValue *value = require_value(object, key, field_path);
    if (!value->is_bool()) {
        fail_parse("WDL_TYPE_MISMATCH", "field must be a boolean", field_path);
    }
    return value->as_bool();
}

uint64_t parse_decimal_uint64(const std::string &value, const std::string &field_path) {
    if (value.empty()) {
        fail_parse("WDL_INVALID_UNSIGNED_INTEGER", "unsigned integer must not be empty",
                   field_path);
    }
    if (value.size() > 1 && value.front() == '0') {
        fail_parse("WDL_INVALID_UNSIGNED_INTEGER",
                   "unsigned integer must use canonical decimal notation", field_path);
    }
    uint64_t parsed = 0;
    for (const char character : value) {
        if (character < '0' || character > '9') {
            fail_parse("WDL_INVALID_UNSIGNED_INTEGER",
                       "unsigned integer must contain decimal digits only", field_path);
        }
        const uint64_t digit = static_cast<uint64_t>(character - '0');
        if (parsed > (std::numeric_limits<uint64_t>::max() - digit) / 10U) {
            fail_parse("WDL_UNSIGNED_INTEGER_OVERFLOW", "unsigned integer exceeds uint64",
                       field_path);
        }
        parsed = parsed * 10U + digit;
    }
    return parsed;
}

uint64_t require_count(const JsonObject &object, const std::string &key,
                       const std::string &field_path) {
    return parse_decimal_uint64(require_string(object, key, field_path), field_path);
}

uint64_t require_quantity(const JsonObject &object, const std::string &key,
                          const std::string &expected_unit, const std::string &field_path) {
    const JsonObject &quantity = require_object(object, key, field_path);
    reject_unknown_fields(quantity, {"value", "unit"}, field_path);
    const std::string value = require_string(quantity, "value", field_path + ".value");
    const std::string unit = require_string(quantity, "unit", field_path + ".unit");
    if (unit != expected_unit) {
        fail_parse("WDL_UNIT_MISMATCH", "expected unit " + expected_unit + ", got " + unit,
                   field_path + ".unit");
    }
    return parse_decimal_uint64(value, field_path + ".value");
}

std::vector<std::string> require_string_array(const JsonObject &object, const std::string &key,
                                              const std::string &field_path) {
    const JsonValue *value = require_value(object, key, field_path);
    if (!value->is_array()) {
        fail_parse("WDL_TYPE_MISMATCH", "field must be an array", field_path);
    }
    std::vector<std::string> result;
    const JsonArray &items = value->as_array();
    result.reserve(items.size());
    for (std::size_t index = 0; index < items.size(); ++index) {
        if (!items[index].is_string()) {
            fail_parse("WDL_TYPE_MISMATCH", "array item must be a string",
                       field_path + "[" + std::to_string(index) + "]");
        }
        result.push_back(items[index].as_string());
    }
    return result;
}

std::map<std::string, std::string> require_string_map(const JsonObject &object,
                                                      const std::string &key,
                                                      const std::string &field_path) {
    const JsonObject &mapping = require_object(object, key, field_path);
    std::map<std::string, std::string> result;
    for (const auto &[map_key, map_value] : mapping) {
        if (!map_value.is_string()) {
            std::string nested_path = field_path;
            nested_path += ".";
            nested_path += map_key;
            fail_parse("WDL_TYPE_MISMATCH", "mapping value must be a string", nested_path);
        }
        result.emplace(map_key, map_value.as_string());
    }
    return result;
}

FieldProductionMode field_production_mode_from_string(const std::string &value,
                                                      const std::string &field_path) {
    if (value == "fixed_config") {
        return FieldProductionMode::FixedConfig;
    }
    if (value == "replay_fact") {
        return FieldProductionMode::ReplayFact;
    }
    if (value == "dynamic_decision") {
        return FieldProductionMode::DynamicDecision;
    }
    if (value == "derived") {
        return FieldProductionMode::Derived;
    }
    fail_parse("WDL_FIELD_PRODUCTION_MODE_INVALID", "unknown field production mode", field_path);
}

TaskScenarioVariables parse_task_scenario(const JsonObject &object) {
    reject_unknown_fields(object,
                          {"scenario_kind", "arrival_process", "request_count", "prompt_tokens_min",
                           "prompt_tokens_max", "decode_tokens_min", "decode_tokens_max",
                           "measurement_start", "measurement_end", "burst_size", "tenant_ids"},
                          "$.task_scenario");
    TaskScenarioVariables variables;
    variables.scenario_kind =
        require_string(object, "scenario_kind", "$.task_scenario.scenario_kind");
    variables.arrival_process =
        require_string(object, "arrival_process", "$.task_scenario.arrival_process");
    variables.request_count =
        require_count(object, "request_count", "$.task_scenario.request_count");
    variables.prompt_tokens_min = require_quantity(object, "prompt_tokens_min", "tokens",
                                                   "$.task_scenario.prompt_tokens_min");
    variables.prompt_tokens_max = require_quantity(object, "prompt_tokens_max", "tokens",
                                                   "$.task_scenario.prompt_tokens_max");
    variables.decode_tokens_min = require_quantity(object, "decode_tokens_min", "tokens",
                                                   "$.task_scenario.decode_tokens_min");
    variables.decode_tokens_max = require_quantity(object, "decode_tokens_max", "tokens",
                                                   "$.task_scenario.decode_tokens_max");
    variables.measurement_start_ps =
        require_quantity(object, "measurement_start", "ps", "$.task_scenario.measurement_start");
    variables.measurement_end_ps =
        require_quantity(object, "measurement_end", "ps", "$.task_scenario.measurement_end");
    variables.burst_size = require_count(object, "burst_size", "$.task_scenario.burst_size");
    variables.tenant_ids = require_string_array(object, "tenant_ids", "$.task_scenario.tenant_ids");
    return variables;
}

SystemStructureVariables parse_system_structure(const JsonObject &object) {
    reject_unknown_fields(object,
                          {"model_id", "engine_type", "engine_semantic_version", "device_ids",
                           "endpoint_ids", "network_domain_ids", "device_to_endpoint",
                           "tensor_parallel_degree", "pipeline_parallel_degree",
                           "expert_parallel_degree", "moe_expert_count", "experts_per_token",
                           "kv_capacity"},
                          "$.system_structure");
    SystemStructureVariables variables;
    variables.model_id = require_string(object, "model_id", "$.system_structure.model_id");
    variables.engine_type = require_string(object, "engine_type", "$.system_structure.engine_type");
    variables.engine_semantic_version = require_string(
        object, "engine_semantic_version", "$.system_structure.engine_semantic_version");
    variables.device_ids =
        require_string_array(object, "device_ids", "$.system_structure.device_ids");
    variables.endpoint_ids =
        require_string_array(object, "endpoint_ids", "$.system_structure.endpoint_ids");
    variables.network_domain_ids =
        require_string_array(object, "network_domain_ids", "$.system_structure.network_domain_ids");
    variables.device_to_endpoint =
        require_string_map(object, "device_to_endpoint", "$.system_structure.device_to_endpoint");
    variables.tensor_parallel_degree = require_count(object, "tensor_parallel_degree",
                                                     "$.system_structure.tensor_parallel_degree");
    variables.pipeline_parallel_degree = require_count(
        object, "pipeline_parallel_degree", "$.system_structure.pipeline_parallel_degree");
    variables.expert_parallel_degree = require_count(object, "expert_parallel_degree",
                                                     "$.system_structure.expert_parallel_degree");
    variables.moe_expert_count =
        require_count(object, "moe_expert_count", "$.system_structure.moe_expert_count");
    variables.experts_per_token =
        require_count(object, "experts_per_token", "$.system_structure.experts_per_token");
    variables.kv_capacity_tokens =
        require_quantity(object, "kv_capacity", "tokens", "$.system_structure.kv_capacity");
    return variables;
}

ExecutionStageRule parse_stage(const JsonObject &object, const std::size_t index) {
    const std::string base = "$.execution_process.stages[" + std::to_string(index) + "]";
    reject_unknown_fields(object,
                          {"stage_id", "stage_kind", "dependencies", "data_range",
                           "collective_participants", "cache_transition"},
                          base);
    ExecutionStageRule stage;
    stage.stage_id = require_string(object, "stage_id", base + ".stage_id");
    stage.stage_kind = require_string(object, "stage_kind", base + ".stage_kind");
    stage.dependency_stage_ids =
        require_string_array(object, "dependencies", base + ".dependencies");
    stage.data_range_tokens =
        require_quantity(object, "data_range", "tokens", base + ".data_range");
    stage.collective_participants =
        require_string_array(object, "collective_participants", base + ".collective_participants");
    stage.cache_transition = require_string(object, "cache_transition", base + ".cache_transition");
    return stage;
}

ExecutionProcessVariables parse_execution_process(const JsonObject &object) {
    reject_unknown_fields(object,
                          {"continuous_batching", "max_active_requests", "max_batch_size",
                           "chunked_prefill", "tile_partition_reference", "communication_domain_id",
                           "moe_routing_mode", "offline_routing_source", "stages"},
                          "$.execution_process");
    ExecutionProcessVariables variables;
    variables.continuous_batching =
        require_bool(object, "continuous_batching", "$.execution_process.continuous_batching");
    variables.max_active_requests =
        require_count(object, "max_active_requests", "$.execution_process.max_active_requests");
    variables.max_batch_size =
        require_count(object, "max_batch_size", "$.execution_process.max_batch_size");
    variables.chunked_prefill_tokens = require_quantity(object, "chunked_prefill", "tokens",
                                                        "$.execution_process.chunked_prefill");
    variables.tile_partition_reference = require_string(
        object, "tile_partition_reference", "$.execution_process.tile_partition_reference");
    variables.communication_domain_id = require_string(
        object, "communication_domain_id", "$.execution_process.communication_domain_id");
    variables.moe_routing_mode =
        require_string(object, "moe_routing_mode", "$.execution_process.moe_routing_mode");
    variables.offline_routing_source = require_string(object, "offline_routing_source",
                                                      "$.execution_process.offline_routing_source");

    const JsonValue *stages_value = require_value(object, "stages", "$.execution_process.stages");
    if (!stages_value->is_array()) {
        fail_parse("WDL_TYPE_MISMATCH", "field must be an array", "$.execution_process.stages");
    }
    const JsonArray &stages = stages_value->as_array();
    variables.stages.reserve(stages.size());
    for (std::size_t index = 0; index < stages.size(); ++index) {
        if (!stages[index].is_object()) {
            fail_parse("WDL_TYPE_MISMATCH", "stage must be an object",
                       "$.execution_process.stages[" + std::to_string(index) + "]");
        }
        variables.stages.push_back(parse_stage(stages[index].as_object(), index));
    }
    return variables;
}

WorkloadEvidence parse_evidence(const JsonObject &object) {
    reject_unknown_fields(object,
                          {"source_mode", "allowed_claim_scope", "source_id", "generation_method"},
                          "$.evidence");
    WorkloadEvidence evidence;
    const std::string source_mode = require_string(object, "source_mode", "$.evidence.source_mode");
    if (!TileSim::Core::is_valid_trace_source_mode(source_mode)) {
        fail_parse("WDL_SOURCE_MODE_INVALID", "unknown trace source mode",
                   "$.evidence.source_mode");
    }
    evidence.source_mode = TileSim::Core::trace_source_mode_from_string(source_mode);

    const std::string claim_scope =
        require_string(object, "allowed_claim_scope", "$.evidence.allowed_claim_scope");
    if (!TileSim::Core::is_valid_claim_scope(claim_scope)) {
        fail_parse("WDL_CLAIM_SCOPE_INVALID", "unknown allowed claim scope",
                   "$.evidence.allowed_claim_scope");
    }
    evidence.allowed_claim_scope = TileSim::Core::allowed_claim_scope_from_string(claim_scope);
    evidence.source_id = require_string(object, "source_id", "$.evidence.source_id");
    evidence.generation_method =
        require_string(object, "generation_method", "$.evidence.generation_method");
    return evidence;
}

std::vector<FieldSource> parse_field_sources(const JsonObject &object) {
    const JsonValue *sources_value = require_value(object, "field_sources", "$.field_sources");
    if (!sources_value->is_array()) {
        fail_parse("WDL_TYPE_MISMATCH", "field must be an array", "$.field_sources");
    }
    std::vector<FieldSource> sources;
    const JsonArray &items = sources_value->as_array();
    sources.reserve(items.size());
    for (std::size_t index = 0; index < items.size(); ++index) {
        const std::string base = "$.field_sources[" + std::to_string(index) + "]";
        if (!items[index].is_object()) {
            fail_parse("WDL_TYPE_MISMATCH", "field source must be an object", base);
        }
        const JsonObject &item = items[index].as_object();
        reject_unknown_fields(item, {"field_path", "production_mode", "source_reference"}, base);
        FieldSource source;
        source.field_path = require_string(item, "field_path", base + ".field_path");
        source.production_mode = field_production_mode_from_string(
            require_string(item, "production_mode", base + ".production_mode"),
            base + ".production_mode");
        source.source_reference =
            require_string(item, "source_reference", base + ".source_reference");
        sources.push_back(std::move(source));
    }
    return sources;
}

WorkloadDescription parse_description(const std::string &json) {
    const JsonValue root = TileSim::Core::JsonParser(json).parse();
    if (!root.is_object()) {
        fail_parse("WDL_ROOT_TYPE_INVALID", "workload description root must be an object", "$.");
    }
    const JsonObject &object = root.as_object();
    reject_unknown_fields(object,
                          {"schema_version", "description_id", "random_seed", "task_scenario",
                           "system_structure", "execution_process", "evidence", "field_sources"},
                          "$");
    WorkloadDescription description;
    description.schema_version = require_string(object, "schema_version", "$.schema_version");
    if (description.schema_version != kWorkloadDescriptionSchemaVersion) {
        fail_parse("WDL_SCHEMA_VERSION_UNSUPPORTED", "unsupported workload description version",
                   "$.schema_version");
    }
    description.description_id = require_string(object, "description_id", "$.description_id");
    description.random_seed = require_count(object, "random_seed", "$.random_seed");
    description.task_scenario =
        parse_task_scenario(require_object(object, "task_scenario", "$.task_scenario"));
    description.system_structure =
        parse_system_structure(require_object(object, "system_structure", "$.system_structure"));
    description.execution_process =
        parse_execution_process(require_object(object, "execution_process", "$.execution_process"));
    description.evidence = parse_evidence(require_object(object, "evidence", "$.evidence"));
    description.field_sources = parse_field_sources(object);
    return description;
}

void add_violation(WorkloadDescriptionValidation &validation, const ConstraintFamily family,
                   const std::string &code, const std::string &message,
                   const std::string &field_path) {
    TileSim::Core::ContractError error;
    error.category = TileSim::Core::ErrorCategory::ContractViolation;
    error.code = code;
    error.message = message;
    error.field_path = field_path;
    error.retriable = false;
    validation.result.errors.push_back(error);
    validation.violations.push_back(ConstraintViolation{family, std::move(error)});
}

bool contains_duplicates(const std::vector<std::string> &values) {
    std::unordered_set<std::string> seen;
    for (const std::string &value : values) {
        if (!seen.insert(value).second) {
            return true;
        }
    }
    return false;
}

bool contains(const std::vector<std::string> &values, const std::string &value) {
    return std::find(values.begin(), values.end(), value) != values.end();
}

bool product_exceeds(const uint64_t lhs, const uint64_t rhs, const uint64_t limit) {
    return rhs != 0U && lhs > limit / rhs;
}

bool is_supported_engine(const std::string &engine) {
    return engine == "vllm" || engine == "sglang" || engine == "tensorrt_llm";
}

bool is_supported_stage_kind(const std::string &kind) {
    return kind == "prefill" || kind == "decode" || kind == "router" || kind == "moe_expert" ||
           kind == "collective" || kind == "kv_handoff";
}

bool stage_graph_has_cycle(const std::vector<ExecutionStageRule> &stages) {
    std::unordered_map<std::string, std::vector<std::string>> dependencies;
    for (const ExecutionStageRule &stage : stages) {
        dependencies.emplace(stage.stage_id, stage.dependency_stage_ids);
    }

    enum class VisitState : std::uint8_t { Unvisited, Visiting, Visited };
    std::unordered_map<std::string, VisitState> states;
    std::function<bool(const std::string &)> visit = [&](const std::string &stage_id) {
        VisitState &state = states[stage_id];
        if (state == VisitState::Visiting) {
            return true;
        }
        if (state == VisitState::Visited) {
            return false;
        }
        state = VisitState::Visiting;
        for (const std::string &dependency : dependencies[stage_id]) {
            if (dependencies.find(dependency) != dependencies.end() && visit(dependency)) {
                return true;
            }
        }
        state = VisitState::Visited;
        return false;
    };

    for (const ExecutionStageRule &stage : stages) {
        if (visit(stage.stage_id)) {
            return true;
        }
    }
    return false;
}

std::string quoted(const std::string &value) {
    return "\"" + TileSim::Core::escape_json_string(value) + "\"";
}

std::string string_array_json(const std::vector<std::string> &values) {
    std::ostringstream output;
    output << "[";
    for (std::size_t index = 0; index < values.size(); ++index) {
        if (index != 0U) {
            output << ",";
        }
        output << quoted(values[index]);
    }
    output << "]";
    return output.str();
}

std::string quantity_json(const uint64_t value, const std::string &unit) {
    return "{\"unit\":" + quoted(unit) + ",\"value\":" + quoted(std::to_string(value)) + "}";
}

template <typename T> void sort_values(std::vector<T> &values) {
    std::sort(values.begin(), values.end());
}

WorkloadDescription normalized_description(WorkloadDescription description) {
    sort_values(description.task_scenario.tenant_ids);
    sort_values(description.system_structure.device_ids);
    sort_values(description.system_structure.endpoint_ids);
    sort_values(description.system_structure.network_domain_ids);
    for (ExecutionStageRule &stage : description.execution_process.stages) {
        sort_values(stage.dependency_stage_ids);
        sort_values(stage.collective_participants);
    }
    std::sort(description.field_sources.begin(), description.field_sources.end(),
              [](const FieldSource &lhs, const FieldSource &rhs) {
                  return lhs.field_path < rhs.field_path;
              });
    return description;
}

std::string canonical_summary(const WorkloadDescription &description) {
    const TaskScenarioVariables &task = description.task_scenario;
    const SystemStructureVariables &system = description.system_structure;
    const ExecutionProcessVariables &execution = description.execution_process;

    std::ostringstream output;
    output << "{"
           << "\"description_id\":" << quoted(description.description_id) << ","
           << "\"evidence\":{"
           << "\"allowed_claim_scope\":"
           << quoted(TileSim::Core::to_string(description.evidence.allowed_claim_scope)) << ","
           << "\"generation_method\":" << quoted(description.evidence.generation_method) << ","
           << "\"source_id\":" << quoted(description.evidence.source_id) << ","
           << "\"source_mode\":"
           << quoted(TileSim::Core::to_string(description.evidence.source_mode)) << "},"
           << "\"execution_process\":{"
           << "\"chunked_prefill\":" << quantity_json(execution.chunked_prefill_tokens, "tokens")
           << ",\"communication_domain_id\":" << quoted(execution.communication_domain_id)
           << ",\"continuous_batching\":" << (execution.continuous_batching ? "true" : "false")
           << ",\"max_active_requests\":" << quoted(std::to_string(execution.max_active_requests))
           << ",\"max_batch_size\":" << quoted(std::to_string(execution.max_batch_size))
           << ",\"moe_routing_mode\":" << quoted(execution.moe_routing_mode)
           << ",\"offline_routing_source\":" << quoted(execution.offline_routing_source)
           << ",\"stages\":[";
    for (std::size_t index = 0; index < execution.stages.size(); ++index) {
        if (index != 0U) {
            output << ",";
        }
        const ExecutionStageRule &stage = execution.stages[index];
        output << "{\"cache_transition\":" << quoted(stage.cache_transition)
               << ",\"collective_participants\":"
               << string_array_json(stage.collective_participants)
               << ",\"data_range\":" << quantity_json(stage.data_range_tokens, "tokens")
               << ",\"dependencies\":" << string_array_json(stage.dependency_stage_ids)
               << ",\"stage_id\":" << quoted(stage.stage_id)
               << ",\"stage_kind\":" << quoted(stage.stage_kind) << "}";
    }
    output << "],\"tile_partition_reference\":" << quoted(execution.tile_partition_reference)
           << "},\"field_sources\":[";
    for (std::size_t index = 0; index < description.field_sources.size(); ++index) {
        if (index != 0U) {
            output << ",";
        }
        const FieldSource &source = description.field_sources[index];
        output << "{\"field_path\":" << quoted(source.field_path)
               << ",\"production_mode\":" << quoted(to_string(source.production_mode))
               << ",\"source_reference\":" << quoted(source.source_reference) << "}";
    }
    output << "],\"random_seed\":" << quoted(std::to_string(description.random_seed))
           << ",\"schema_version\":" << quoted(description.schema_version)
           << ",\"system_structure\":{"
           << "\"device_ids\":" << string_array_json(system.device_ids)
           << ",\"device_to_endpoint\":{";

    bool first_mapping = true;
    for (const auto &[device, endpoint] : system.device_to_endpoint) {
        if (!first_mapping) {
            output << ",";
        }
        first_mapping = false;
        output << quoted(device) << ":" << quoted(endpoint);
    }
    output << "},\"endpoint_ids\":" << string_array_json(system.endpoint_ids)
           << ",\"engine_semantic_version\":" << quoted(system.engine_semantic_version)
           << ",\"engine_type\":" << quoted(system.engine_type) << ",\"expert_parallel_degree\":"
           << quoted(std::to_string(system.expert_parallel_degree))
           << ",\"experts_per_token\":" << quoted(std::to_string(system.experts_per_token))
           << ",\"kv_capacity\":" << quantity_json(system.kv_capacity_tokens, "tokens")
           << ",\"model_id\":" << quoted(system.model_id)
           << ",\"moe_expert_count\":" << quoted(std::to_string(system.moe_expert_count))
           << ",\"network_domain_ids\":" << string_array_json(system.network_domain_ids)
           << ",\"pipeline_parallel_degree\":"
           << quoted(std::to_string(system.pipeline_parallel_degree))
           << ",\"tensor_parallel_degree\":"
           << quoted(std::to_string(system.tensor_parallel_degree)) << "},"
           << "\"task_scenario\":{"
           << "\"arrival_process\":" << quoted(task.arrival_process)
           << ",\"burst_size\":" << quoted(std::to_string(task.burst_size))
           << ",\"decode_tokens_max\":" << quantity_json(task.decode_tokens_max, "tokens")
           << ",\"decode_tokens_min\":" << quantity_json(task.decode_tokens_min, "tokens")
           << ",\"measurement_end\":" << quantity_json(task.measurement_end_ps, "ps")
           << ",\"measurement_start\":" << quantity_json(task.measurement_start_ps, "ps")
           << ",\"prompt_tokens_max\":" << quantity_json(task.prompt_tokens_max, "tokens")
           << ",\"prompt_tokens_min\":" << quantity_json(task.prompt_tokens_min, "tokens")
           << ",\"request_count\":" << quoted(std::to_string(task.request_count))
           << ",\"scenario_kind\":" << quoted(task.scenario_kind)
           << ",\"tenant_ids\":" << string_array_json(task.tenant_ids) << "}}";
    return output.str();
}

std::string stable_fingerprint(const std::string &value) {
    uint64_t hash = 14695981039346656037ULL;
    for (const unsigned char character : value) {
        hash ^= static_cast<uint64_t>(character);
        hash *= 1099511628211ULL;
    }
    std::ostringstream output;
    output << "fnv1a64:" << std::hex << std::setfill('0') << std::setw(16) << hash;
    return output.str();
}

} // namespace

bool WorkloadDescriptionValidation::valid() const noexcept {
    return result.succeeded() && violations.empty();
}

bool WorkloadDescriptionLoadResult::succeeded() const noexcept {
    return result.succeeded() && validation.valid();
}

WorkloadDescriptionLoadResult
WorkloadDescriptionLoader::load_from_file(const std::string &path) const noexcept {
    try {
        return load_from_json(TileSim::Core::read_text_file_or_throw(path));
    } catch (const std::exception &error) {
        WorkloadDescriptionLoadResult load_result;
        load_result.result = TileSim::Core::contract_fail_closed(
            TileSim::Core::ErrorCategory::InvalidInput, "WDL_FILE_READ_FAILED", error.what(), path);
        load_result.validation.result = load_result.result;
        return load_result;
    }
}

WorkloadDescriptionLoadResult
WorkloadDescriptionLoader::load_from_json(const std::string &json) const noexcept {
    WorkloadDescriptionLoadResult load_result;
    try {
        const WorkloadDescription description = parse_description(json);
        load_result.validation = validate(description);
        load_result.result = load_result.validation.result;
        if (!load_result.validation.valid()) {
            return load_result;
        }
        load_result.frozen_configuration = freeze(description);
        return load_result;
    } catch (const DescriptionParseError &error) {
        load_result.result =
            TileSim::Core::contract_fail_closed(TileSim::Core::ErrorCategory::InvalidInput,
                                                error.code(), error.what(), error.field_path());
    } catch (const std::exception &error) {
        load_result.result = TileSim::Core::contract_fail_closed(
            TileSim::Core::ErrorCategory::InvalidInput, "WDL_INVALID_JSON", error.what(), "$.");
    }
    load_result.validation.result = load_result.result;
    return load_result;
}

WorkloadDescriptionValidation
WorkloadDescriptionLoader::validate(const WorkloadDescription &description) {
    WorkloadDescriptionValidation validation;
    validation.result.status = TileSim::Core::ResultStatus::Rejected;

    const TaskScenarioVariables &task = description.task_scenario;
    if (description.description_id.empty()) {
        add_violation(validation, ConstraintFamily::TaskScenario, "WDL_DESCRIPTION_ID_EMPTY",
                      "description_id must not be empty", "$.description_id");
    }
    if (task.scenario_kind.empty()) {
        add_violation(validation, ConstraintFamily::TaskScenario, "WDL_SCENARIO_KIND_EMPTY",
                      "scenario kind must not be empty", "$.task_scenario.scenario_kind");
    }
    if (task.arrival_process != "fixed_interval" && task.arrival_process != "poisson" &&
        task.arrival_process != "replay") {
        add_violation(validation, ConstraintFamily::TaskScenario, "WDL_ARRIVAL_PROCESS_INVALID",
                      "arrival process must be fixed_interval, poisson, or replay",
                      "$.task_scenario.arrival_process");
    }
    if (task.request_count == 0U) {
        add_violation(validation, ConstraintFamily::TaskScenario, "WDL_REQUEST_COUNT_ZERO",
                      "request count must be positive", "$.task_scenario.request_count");
    }
    if (task.prompt_tokens_min > task.prompt_tokens_max) {
        add_violation(validation, ConstraintFamily::TaskScenario, "WDL_PROMPT_RANGE_INVALID",
                      "prompt token minimum exceeds maximum", "$.task_scenario.prompt_tokens_min");
    }
    if (task.decode_tokens_min > task.decode_tokens_max) {
        add_violation(validation, ConstraintFamily::TaskScenario, "WDL_DECODE_RANGE_INVALID",
                      "decode token minimum exceeds maximum", "$.task_scenario.decode_tokens_min");
    }
    if (task.prompt_tokens_max == 0U && task.decode_tokens_max == 0U) {
        add_violation(validation, ConstraintFamily::TaskScenario, "WDL_TOKEN_RANGE_EMPTY",
                      "at least one prompt or decode token must be generated", "$.task_scenario");
    }
    if (task.measurement_end_ps <= task.measurement_start_ps) {
        add_violation(validation, ConstraintFamily::TaskScenario, "WDL_MEASUREMENT_WINDOW_INVALID",
                      "measurement end must be after measurement start",
                      "$.task_scenario.measurement_end");
    }
    if (task.burst_size == 0U ||
        (task.request_count != 0U && task.burst_size > task.request_count)) {
        add_violation(validation, ConstraintFamily::TaskScenario, "WDL_BURST_SIZE_INVALID",
                      "burst size must be in [1, request_count]", "$.task_scenario.burst_size");
    }
    if (task.tenant_ids.empty() || contains_duplicates(task.tenant_ids)) {
        add_violation(validation, ConstraintFamily::TaskScenario, "WDL_TENANTS_INVALID",
                      "tenant identifiers must be non-empty and unique",
                      "$.task_scenario.tenant_ids");
    }

    const SystemStructureVariables &system = description.system_structure;
    if (system.model_id.empty()) {
        add_violation(validation, ConstraintFamily::SystemStructure, "WDL_MODEL_ID_EMPTY",
                      "model identifier must not be empty", "$.system_structure.model_id");
    }
    if (!is_supported_engine(system.engine_type)) {
        add_violation(validation, ConstraintFamily::SystemStructure, "WDL_ENGINE_TYPE_UNSUPPORTED",
                      "engine type must be vllm, sglang, or tensorrt_llm",
                      "$.system_structure.engine_type");
    }
    if (system.engine_semantic_version.empty()) {
        add_violation(validation, ConstraintFamily::SystemStructure, "WDL_ENGINE_VERSION_EMPTY",
                      "engine semantic version must not be empty",
                      "$.system_structure.engine_semantic_version");
    }
    if (system.device_ids.empty() || contains_duplicates(system.device_ids)) {
        add_violation(validation, ConstraintFamily::SystemStructure, "WDL_DEVICES_INVALID",
                      "device identifiers must be non-empty and unique",
                      "$.system_structure.device_ids");
    }
    if (system.endpoint_ids.empty() || contains_duplicates(system.endpoint_ids)) {
        add_violation(validation, ConstraintFamily::SystemStructure, "WDL_ENDPOINTS_INVALID",
                      "endpoint identifiers must be non-empty and unique",
                      "$.system_structure.endpoint_ids");
    }
    if (system.network_domain_ids.empty() || contains_duplicates(system.network_domain_ids)) {
        add_violation(validation, ConstraintFamily::SystemStructure, "WDL_NETWORK_DOMAINS_INVALID",
                      "network domain identifiers must be non-empty and unique",
                      "$.system_structure.network_domain_ids");
    }
    if (system.tensor_parallel_degree == 0U || system.pipeline_parallel_degree == 0U ||
        system.expert_parallel_degree == 0U) {
        add_violation(validation, ConstraintFamily::SystemStructure, "WDL_PARALLEL_DEGREE_ZERO",
                      "parallel degrees must be positive", "$.system_structure");
    } else if (product_exceeds(system.tensor_parallel_degree, system.pipeline_parallel_degree,
                               static_cast<uint64_t>(system.device_ids.size())) ||
               system.tensor_parallel_degree * system.pipeline_parallel_degree >
                   static_cast<uint64_t>(system.device_ids.size())) {
        add_violation(validation, ConstraintFamily::SystemStructure,
                      "WDL_PARALLEL_PLACEMENT_INFEASIBLE",
                      "tensor and pipeline parallel product exceeds available devices",
                      "$.system_structure.tensor_parallel_degree");
    }
    if (system.kv_capacity_tokens == 0U) {
        add_violation(validation, ConstraintFamily::SystemStructure, "WDL_KV_CAPACITY_ZERO",
                      "KV capacity must be positive", "$.system_structure.kv_capacity");
    }
    if ((system.moe_expert_count == 0U) != (system.experts_per_token == 0U)) {
        add_violation(validation, ConstraintFamily::SystemStructure,
                      "WDL_MOE_DENSE_SPARSE_MISMATCH",
                      "MoE expert count and experts per token must both be zero or both positive",
                      "$.system_structure.moe_expert_count");
    }
    if (system.moe_expert_count != 0U) {
        if (system.experts_per_token > system.moe_expert_count) {
            add_violation(validation, ConstraintFamily::SystemStructure, "WDL_MOE_TOPK_INVALID",
                          "experts per token exceeds total expert count",
                          "$.system_structure.experts_per_token");
        }
        if (system.moe_expert_count % system.expert_parallel_degree != 0U) {
            add_violation(validation, ConstraintFamily::SystemStructure,
                          "WDL_EXPERT_PLACEMENT_INFEASIBLE",
                          "expert count must be divisible by expert parallel degree",
                          "$.system_structure.expert_parallel_degree");
        }
    }
    for (const std::string &device_id : system.device_ids) {
        const auto mapping = system.device_to_endpoint.find(device_id);
        if (mapping == system.device_to_endpoint.end()) {
            add_violation(validation, ConstraintFamily::SystemStructure,
                          "WDL_DEVICE_ENDPOINT_MISSING",
                          "every device must map to a network endpoint",
                          "$.system_structure.device_to_endpoint." + device_id);
        } else if (!contains(system.endpoint_ids, mapping->second)) {
            add_violation(validation, ConstraintFamily::SystemStructure,
                          "WDL_ENDPOINT_REFERENCE_MISSING",
                          "device mapping references an unknown endpoint",
                          "$.system_structure.device_to_endpoint." + device_id);
        }
    }
    for (const auto &[device_id, endpoint_id] : system.device_to_endpoint) {
        (void)endpoint_id;
        if (!contains(system.device_ids, device_id)) {
            add_violation(validation, ConstraintFamily::SystemStructure,
                          "WDL_DEVICE_REFERENCE_MISSING",
                          "device-to-endpoint mapping references an unknown device",
                          "$.system_structure.device_to_endpoint." + device_id);
        }
    }

    const ExecutionProcessVariables &execution = description.execution_process;
    if (execution.stages.empty()) {
        add_violation(validation, ConstraintFamily::ExecutionProcess, "WDL_STAGES_EMPTY",
                      "execution process must define at least one stage",
                      "$.execution_process.stages");
    }
    if (execution.max_active_requests == 0U || execution.max_batch_size == 0U ||
        execution.max_batch_size > execution.max_active_requests) {
        add_violation(
            validation, ConstraintFamily::ExecutionProcess, "WDL_BATCH_LIMITS_INVALID",
            "batch limits must be positive and max_batch_size must not exceed max_active_requests",
            "$.execution_process.max_batch_size");
    }
    if (execution.chunked_prefill_tokens > task.prompt_tokens_max) {
        add_violation(validation, ConstraintFamily::ExecutionProcess,
                      "WDL_CHUNKED_PREFILL_RANGE_INVALID",
                      "chunked prefill size exceeds maximum prompt length",
                      "$.execution_process.chunked_prefill");
    }
    if (execution.tile_partition_reference.empty()) {
        add_violation(validation, ConstraintFamily::ExecutionProcess,
                      "WDL_PARTITION_REFERENCE_EMPTY",
                      "Tile-granularity partition reference must not be empty",
                      "$.execution_process.tile_partition_reference");
    }
    if (!contains(system.network_domain_ids, execution.communication_domain_id)) {
        add_violation(validation, ConstraintFamily::ExecutionProcess,
                      "WDL_COMMUNICATION_DOMAIN_MISSING",
                      "communication domain is not declared by system structure",
                      "$.execution_process.communication_domain_id");
    }
    if (system.moe_expert_count == 0U) {
        if (execution.moe_routing_mode != "none") {
            add_violation(validation, ConstraintFamily::ExecutionProcess,
                          "WDL_DENSE_ROUTING_MODE_INVALID",
                          "dense models must use moe_routing_mode=none",
                          "$.execution_process.moe_routing_mode");
        }
    } else if (execution.moe_routing_mode == "offline") {
        if (execution.offline_routing_source.empty()) {
            add_violation(validation, ConstraintFamily::ExecutionProcess,
                          "WDL_OFFLINE_ROUTING_SOURCE_MISSING",
                          "offline MoE routing requires a replay source",
                          "$.execution_process.offline_routing_source");
        }
    } else if (execution.moe_routing_mode == "online") {
        if (!execution.offline_routing_source.empty()) {
            add_violation(validation, ConstraintFamily::ExecutionProcess,
                          "WDL_ONLINE_ROUTING_REPLAY_CONFLICT",
                          "online MoE routing must not provide an offline routing fact",
                          "$.execution_process.offline_routing_source");
        }
    } else {
        add_violation(validation, ConstraintFamily::ExecutionProcess,
                      "WDL_MOE_ROUTING_MODE_INVALID",
                      "MoE routing mode must be online or offline for sparse models",
                      "$.execution_process.moe_routing_mode");
    }

    std::unordered_set<std::string> stage_ids;
    for (std::size_t index = 0; index < execution.stages.size(); ++index) {
        const ExecutionStageRule &stage = execution.stages[index];
        const std::string base = "$.execution_process.stages[" + std::to_string(index) + "]";
        if (stage.stage_id.empty() || !stage_ids.insert(stage.stage_id).second) {
            add_violation(validation, ConstraintFamily::ExecutionProcess, "WDL_STAGE_ID_INVALID",
                          "stage identifiers must be non-empty and unique", base + ".stage_id");
        }
        if (!is_supported_stage_kind(stage.stage_kind)) {
            add_violation(validation, ConstraintFamily::ExecutionProcess,
                          "WDL_STAGE_KIND_UNSUPPORTED", "unsupported execution stage kind",
                          base + ".stage_kind");
        }
        const uint64_t max_data_range = std::max(task.prompt_tokens_max, task.decode_tokens_max);
        if (stage.data_range_tokens == 0U || stage.data_range_tokens > max_data_range) {
            add_violation(validation, ConstraintFamily::ExecutionProcess,
                          "WDL_STAGE_DATA_RANGE_INVALID",
                          "stage data range must be positive and within scenario token bounds",
                          base + ".data_range");
        }
        if (contains_duplicates(stage.dependency_stage_ids) ||
            contains(stage.dependency_stage_ids, stage.stage_id)) {
            add_violation(validation, ConstraintFamily::ExecutionProcess,
                          "WDL_STAGE_DEPENDENCIES_INVALID",
                          "stage dependencies must be unique and must not contain self references",
                          base + ".dependencies");
        }
        if (contains_duplicates(stage.collective_participants)) {
            add_violation(validation, ConstraintFamily::ExecutionProcess,
                          "WDL_COLLECTIVE_PARTICIPANTS_DUPLICATED",
                          "collective participants must be unique",
                          base + ".collective_participants");
        }
        for (const std::string &participant : stage.collective_participants) {
            if (!contains(system.device_ids, participant)) {
                add_violation(validation, ConstraintFamily::ExecutionProcess,
                              "WDL_COLLECTIVE_PARTICIPANT_MISSING",
                              "collective participant is not a declared device",
                              base + ".collective_participants");
            }
        }
        if (stage.stage_kind == "collective" && stage.collective_participants.size() < 2U) {
            add_violation(validation, ConstraintFamily::ExecutionProcess,
                          "WDL_COLLECTIVE_PARTICIPANTS_INSUFFICIENT",
                          "collective stages require at least two participants",
                          base + ".collective_participants");
        }
    }
    for (std::size_t index = 0; index < execution.stages.size(); ++index) {
        for (const std::string &dependency : execution.stages[index].dependency_stage_ids) {
            if (stage_ids.find(dependency) == stage_ids.end()) {
                add_violation(
                    validation, ConstraintFamily::ExecutionProcess, "WDL_STAGE_DEPENDENCY_MISSING",
                    "stage dependency references an unknown stage",
                    "$.execution_process.stages[" + std::to_string(index) + "].dependencies");
            }
        }
    }
    if (stage_graph_has_cycle(execution.stages)) {
        add_violation(validation, ConstraintFamily::ExecutionProcess, "WDL_STAGE_DEPENDENCY_CYCLE",
                      "execution stage dependency graph must be acyclic",
                      "$.execution_process.stages");
    }

    std::unordered_set<std::string> field_paths;
    if (description.field_sources.empty()) {
        add_violation(validation, ConstraintFamily::TaskScenario, "WDL_FIELD_SOURCES_EMPTY",
                      "at least one field source record is required", "$.field_sources");
    }
    for (std::size_t index = 0; index < description.field_sources.size(); ++index) {
        const FieldSource &source = description.field_sources[index];
        const std::string base = "$.field_sources[" + std::to_string(index) + "]";
        if (source.field_path.empty() || !field_paths.insert(source.field_path).second) {
            add_violation(validation, ConstraintFamily::TaskScenario,
                          "WDL_FIELD_SOURCE_PATH_INVALID",
                          "field source paths must be non-empty and unique", base + ".field_path");
        }
        if (source.production_mode == FieldProductionMode::ReplayFact &&
            source.source_reference.empty()) {
            add_violation(validation, ConstraintFamily::TaskScenario,
                          "WDL_REPLAY_SOURCE_REFERENCE_MISSING",
                          "replay facts require a source reference", base + ".source_reference");
        }
    }
    if (description.evidence.source_id.empty() || description.evidence.generation_method.empty()) {
        add_violation(validation, ConstraintFamily::TaskScenario,
                      "WDL_EVIDENCE_REFERENCE_INCOMPLETE",
                      "evidence source and generation method must not be empty", "$.evidence");
    }

    if (description.evidence.source_mode != TileSim::Core::TraceSourceMode::RealTrace &&
        (description.evidence.allowed_claim_scope ==
             TileSim::Core::AllowedClaimScope::CalibratedPrediction ||
         description.evidence.allowed_claim_scope ==
             TileSim::Core::AllowedClaimScope::HeldOutValidation)) {
        add_violation(validation, ConstraintFamily::TaskScenario,
                      "WDL_EVIDENCE_CLAIM_SCOPE_EXCEEDED",
                      "non-real inputs cannot claim calibrated prediction or held-out validation",
                      "$.evidence.allowed_claim_scope");
    }

    if (validation.violations.empty()) {
        validation.result = TileSim::Core::contract_success();
    }
    return validation;
}

FrozenWorkloadConfiguration
WorkloadDescriptionLoader::freeze(const WorkloadDescription &description) {
    const WorkloadDescriptionValidation validation = validate(description);
    if (!validation.valid()) {
        throw std::invalid_argument("cannot freeze an invalid workload description");
    }
    FrozenWorkloadConfiguration frozen;
    frozen.description = normalized_description(description);
    frozen.canonical_summary = canonical_summary(frozen.description);
    frozen.fingerprint = stable_fingerprint(frozen.canonical_summary);
    return frozen;
}

std::string to_string(const FieldProductionMode value) {
    switch (value) {
    case FieldProductionMode::FixedConfig:
        return "fixed_config";
    case FieldProductionMode::ReplayFact:
        return "replay_fact";
    case FieldProductionMode::DynamicDecision:
        return "dynamic_decision";
    case FieldProductionMode::Derived:
        return "derived";
    }
    return "fixed_config";
}

std::string to_string(const ConstraintFamily value) {
    switch (value) {
    case ConstraintFamily::TaskScenario:
        return "task_scenario";
    case ConstraintFamily::SystemStructure:
        return "system_structure";
    case ConstraintFamily::ExecutionProcess:
        return "execution_process";
    }
    return "task_scenario";
}

} // namespace Workload
} // namespace TileSim
