#include "Core/AgentOrchestration.h"

#include "Core/JsonValue.h"
#include "Core/TextSupport.h"

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <set>
#include <sstream>
#include <stdexcept>

namespace TileSim {
namespace Core {

namespace {

constexpr std::uintmax_t kMaximumAgentIntentBytes = std::uintmax_t{1} * 1024U * 1024U;
constexpr std::uintmax_t kMaximumAgentInputBytes = std::uintmax_t{64} * 1024U * 1024U;

void require_bounded_regular_file(const std::string &path, const std::uintmax_t maximum_bytes,
                                  const std::string &description) {
    std::error_code file_error;
    const bool regular = std::filesystem::is_regular_file(path, file_error);
    const std::uintmax_t size = regular ? std::filesystem::file_size(path, file_error) : 0U;
    if (file_error || !regular) {
        throw std::invalid_argument(description +
                                    " must identify a readable regular file: " + path);
    }
    if (size > maximum_bytes) {
        throw std::invalid_argument(description + " exceeds its bounded file-size limit: " + path);
    }
}

std::string read_bounded_text(const std::string &path, const std::uintmax_t maximum_bytes,
                              const std::string &description) {
    require_bounded_regular_file(path, maximum_bytes, description);
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        throw std::invalid_argument("unable to open " + description + ": " + path);
    }
    std::ostringstream buffer;
    buffer << input.rdbuf();
    if (!input.good() && !input.eof()) {
        throw std::invalid_argument("unable to read " + description + ": " + path);
    }
    return buffer.str();
}

std::string read_text(const std::string &path) {
    return read_bounded_text(path, kMaximumAgentIntentBytes, "structured Agent intent");
}

std::string quote(const std::string &value) {
    return "\"" + escape_json_string(value) + "\"";
}

std::string digest_text(const std::string &text) {
    uint64_t hash = 14695981039346656037ULL;
    for (const unsigned char byte : text) {
        hash ^= static_cast<uint64_t>(byte);
        hash *= 1099511628211ULL;
    }
    std::ostringstream out;
    out << "fnv1a64:" << std::hex << std::setw(16) << std::setfill('0') << hash;
    return out.str();
}

std::string digest_file(const std::string &path, const std::uintmax_t maximum_bytes) {
    require_bounded_regular_file(path, maximum_bytes, "Agent digest input");
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        throw std::invalid_argument("unable to open file for digest: " + path);
    }
    uint64_t hash = 14695981039346656037ULL;
    char buffer[8192];
    while (input.read(buffer, sizeof(buffer)) || input.gcount() > 0) {
        const std::streamsize count = input.gcount();
        for (std::streamsize index = 0; index < count; ++index) {
            hash ^= static_cast<uint64_t>(static_cast<unsigned char>(buffer[index]));
            hash *= 1099511628211ULL;
        }
    }
    if (!input.eof()) {
        throw std::invalid_argument("unable to read file for digest: " + path);
    }
    std::ostringstream out;
    out << "fnv1a64:" << std::hex << std::setw(16) << std::setfill('0') << hash;
    return out.str();
}

const JsonValue *require_member(const JsonObject &object, const std::string &key) {
    const auto it = object.find(key);
    if (it == object.end()) {
        throw std::invalid_argument("missing required Agent intent field: " + key);
    }
    return &it->second;
}

std::string require_string(const JsonObject &object, const std::string &key) {
    const JsonValue &value = *require_member(object, key);
    if (!value.is_string() || value.as_string().empty()) {
        throw std::invalid_argument("Agent intent field must be a nonempty string: " + key);
    }
    return value.as_string();
}

std::vector<std::string> require_string_array(const JsonObject &object, const std::string &key) {
    const JsonValue &value = *require_member(object, key);
    if (!value.is_array() || value.as_array().empty()) {
        throw std::invalid_argument("Agent intent field must be a nonempty array: " + key);
    }
    std::set<std::string> unique;
    std::vector<std::string> result;
    for (const JsonValue &entry : value.as_array()) {
        if (!entry.is_string() || entry.as_string().empty() ||
            !unique.insert(entry.as_string()).second) {
            throw std::invalid_argument("Agent artifact queries must be unique nonempty strings");
        }
        result.push_back(entry.as_string());
    }
    std::sort(result.begin(), result.end());
    return result;
}

StructuredAgentIntent parse_intent(const std::string &text) {
    const JsonValue root = JsonParser(text).parse();
    if (!root.is_object()) {
        throw std::invalid_argument("structured Agent intent root must be an object");
    }
    const JsonObject &object = root.as_object();
    const std::set<std::string> allowed = {"schema_version",
                                           "intent_id",
                                           "action",
                                           "mode",
                                           "from",
                                           "to",
                                           "trace_path",
                                           "topology_path",
                                           "trace_kind",
                                           "source_mode",
                                           "calibration_level",
                                           "allowed_claim_scope",
                                           "fidelity_policy",
                                           "artifact_queries"};
    for (const auto &entry : object) {
        if (allowed.find(entry.first) == allowed.end()) {
            throw std::invalid_argument("unknown structured Agent intent field: " + entry.first);
        }
    }
    StructuredAgentIntent intent;
    intent.schema_version = require_string(object, "schema_version");
    intent.intent_id = require_string(object, "intent_id");
    intent.action = require_string(object, "action");
    intent.mode = require_string(object, "mode");
    intent.from_subsystem = require_string(object, "from");
    intent.to_subsystem = require_string(object, "to");
    intent.trace_path = require_string(object, "trace_path");
    intent.topology_path = require_string(object, "topology_path");
    intent.trace_kind = require_string(object, "trace_kind");
    intent.source_mode = require_string(object, "source_mode");
    intent.calibration_level = require_string(object, "calibration_level");
    intent.allowed_claim_scope = require_string(object, "allowed_claim_scope");
    intent.fidelity_policy = require_string(object, "fidelity_policy");
    intent.artifact_queries = require_string_array(object, "artifact_queries");
    return intent;
}

void append_error(AgentOrchestrationReport &report, const ErrorCategory category,
                  const std::string &code, const std::string &message,
                  const std::string &field_path) {
    ContractError error;
    error.category = category;
    error.code = code;
    error.message = message;
    error.field_path = field_path;
    report.errors.push_back(error);
}

void append_tool(AgentOrchestrationReport &report, const std::string &tool_name,
                 const std::string &status, const std::string &input_digest,
                 const std::string &output_reference) {
    AgentToolCallRecord record;
    record.sequence = static_cast<uint64_t>(report.tool_calls.size() + 1U);
    record.tool_name = tool_name;
    record.status = status;
    record.input_digest = input_digest;
    record.output_reference = output_reference;
    report.tool_calls.push_back(std::move(record));
}

bool valid_subsystem_label(const std::string &value) {
    return value == "S0" || value == "S1" || value == "S2" || value == "S3" || value == "S4" ||
           value == "S5" || value == "S6";
}

bool valid_artifact_query(const std::string &value) {
    return value == "metrics_report" || value == "tail_cause_chain_report" ||
           value == "execution_envelope" || value == "validation_report" ||
           value == "design_space_report";
}

bool compatible_trace_kind(const StructuredAgentIntent &intent) {
    if (intent.from_subsystem == "S0")
        return intent.trace_kind == "s0_workload";
    if (intent.from_subsystem == "S1")
        return intent.trace_kind == "s1_runtime";
    if (intent.from_subsystem == "S2") {
        return intent.trace_kind == "s2_execution" || intent.trace_kind == "s2_kernel";
    }
    if (intent.from_subsystem == "S3")
        return intent.trace_kind == "s3_memory";
    if (intent.from_subsystem == "S4")
        return intent.trace_kind == "s4_device";
    if (intent.from_subsystem == "S5")
        return intent.trace_kind == "s5_collective";
    return false;
}

bool compatible_provenance(const StructuredAgentIntent &intent) {
    if (intent.source_mode == "synthetic_trace") {
        return intent.calibration_level == "uncalibrated" &&
               (intent.allowed_claim_scope == "exploratory" ||
                intent.allowed_claim_scope == "comparative");
    }
    if (intent.source_mode == "compatibility_harness_trace") {
        return (intent.calibration_level == "uncalibrated" ||
                intent.calibration_level == "partially_calibrated") &&
               (intent.allowed_claim_scope == "exploratory" ||
                intent.allowed_claim_scope == "comparative");
    }
    if (intent.source_mode != "real_trace") {
        return false;
    }
    if (intent.calibration_level == "uncalibrated") {
        return intent.allowed_claim_scope == "exploratory";
    }
    if (intent.calibration_level == "partially_calibrated") {
        return intent.allowed_claim_scope == "comparative";
    }
    if (intent.calibration_level == "calibrated") {
        return intent.allowed_claim_scope == "calibrated_prediction";
    }
    return intent.calibration_level == "held_out_validated" &&
           intent.allowed_claim_scope == "held_out_validation";
}

void validate_embedded_trace_provenance(const StructuredAgentIntent &intent,
                                        AgentOrchestrationReport &report) {
    try {
        const JsonValue root =
            JsonParser(read_bounded_text(intent.trace_path, kMaximumAgentInputBytes,
                                         "Agent Trace provenance input"))
                .parse();
        if (!root.is_object()) {
            return;
        }
        const auto provenance = root.as_object().find("trace_provenance");
        if (provenance == root.as_object().end()) {
            const std::string default_source_mode =
                intent.mode == "real" ? "real_trace" : "synthetic_trace";
            if (intent.source_mode != default_source_mode ||
                intent.calibration_level != "uncalibrated" ||
                intent.allowed_claim_scope != "exploratory") {
                append_error(
                    report, ErrorCategory::ContractViolation, "AGENT_TRACE_PROVENANCE_CONFLICT",
                    "a Trace without embedded provenance can only use the loader's uncalibrated "
                    "execution-mode defaults",
                    "trace_path.trace_provenance");
            }
            return;
        }
        if (!provenance->second.is_object()) {
            append_error(report, ErrorCategory::ContractViolation, "AGENT_TRACE_PROVENANCE_INVALID",
                         "embedded trace_provenance must be an object",
                         "trace_path.trace_provenance");
            return;
        }
        const JsonObject &object = provenance->second.as_object();
        const std::array<std::pair<std::string, std::string>, 4> expected = {
            std::pair<std::string, std::string>{"source_mode", intent.source_mode},
            {"calibration_level", intent.calibration_level},
            {"allowed_claim_scope", intent.allowed_claim_scope},
            {"trace_kind", intent.trace_kind}};
        for (const auto &entry : expected) {
            const auto field = object.find(entry.first);
            if (field == object.end() || !field->second.is_string() ||
                field->second.as_string().empty()) {
                append_error(report, ErrorCategory::ContractViolation,
                             "AGENT_TRACE_PROVENANCE_INVALID",
                             "embedded Trace provenance is missing a required identity field",
                             "trace_path.trace_provenance." + entry.first);
                return;
            }
            if (field->second.as_string() != entry.second) {
                append_error(
                    report, ErrorCategory::ContractViolation, "AGENT_TRACE_PROVENANCE_CONFLICT",
                    "structured Agent intent provenance must match embedded Trace provenance",
                    "trace_path.trace_provenance." + entry.first);
                return;
            }
        }
    } catch (const std::exception &error) {
        append_error(report, ErrorCategory::InvalidInput, "AGENT_TRACE_PROVENANCE_INVALID",
                     error.what(), "trace_path.trace_provenance");
    }
}

bool validate_intent(const StructuredAgentIntent &intent, AgentOrchestrationReport &report) {
    if (intent.schema_version != kStructuredAgentIntentSchemaVersion) {
        append_error(report, ErrorCategory::InvalidInput, "AGENT_INTENT_SCHEMA_UNSUPPORTED",
                     "unsupported structured Agent intent schema_version", "schema_version");
    }
    if (intent.action != "run_range") {
        append_error(report, ErrorCategory::UnsupportedFeature, "AGENT_ACTION_UNSUPPORTED",
                     "only run_range is supported", "action");
    }
    if (intent.mode != "dev" && intent.mode != "real") {
        append_error(report, ErrorCategory::InvalidInput, "AGENT_MODE_INVALID",
                     "mode must be dev or real", "mode");
    }
    if (!valid_subsystem_label(intent.from_subsystem) ||
        !valid_subsystem_label(intent.to_subsystem)) {
        append_error(report, ErrorCategory::InvalidInput, "AGENT_BOUNDARY_INVALID",
                     "Agent boundaries must be canonical modeled subsystems S0-S6", "from/to");
    } else {
        const SubsystemId from = subsystem_id_from_string(intent.from_subsystem);
        const SubsystemId to = subsystem_id_from_string(intent.to_subsystem);
        if (static_cast<int>(from) > static_cast<int>(to)) {
            append_error(report, ErrorCategory::InvalidInput, "AGENT_RANGE_REVERSED",
                         "from must not follow to in the canonical range", "from/to");
        }
        if (from == SubsystemId::S6) {
            append_error(report, ErrorCategory::UnsupportedFeature,
                         "AGENT_ENTRY_BOUNDARY_UNSUPPORTED",
                         "S6 is an output boundary, not a supported Agent entry trace", "from");
        }
    }
    if (!compatible_trace_kind(intent)) {
        append_error(report, ErrorCategory::ContractViolation, "AGENT_TRACE_KIND_BOUNDARY_MISMATCH",
                     "trace_kind must match the canonical entry subsystem boundary", "trace_kind");
    }
    if (!is_valid_trace_source_mode(intent.source_mode) ||
        !is_valid_calibration_level(intent.calibration_level) ||
        !is_valid_claim_scope(intent.allowed_claim_scope) || !compatible_provenance(intent)) {
        append_error(report, ErrorCategory::ContractViolation,
                     "AGENT_PROVENANCE_COMBINATION_INVALID",
                     "source mode, calibration level, and allowed claim scope are incompatible",
                     "source_mode/calibration_level/allowed_claim_scope");
    }
    if (intent.fidelity_policy != "default" && intent.fidelity_policy != "analytical" &&
        intent.fidelity_policy != "des" && intent.fidelity_policy != "cycle") {
        append_error(report, ErrorCategory::InvalidInput, "AGENT_FIDELITY_POLICY_INVALID",
                     "unsupported fidelity policy", "fidelity_policy");
    }
    for (const auto &query : intent.artifact_queries) {
        if (!valid_artifact_query(query)) {
            append_error(report, ErrorCategory::InvalidInput, "AGENT_ARTIFACT_QUERY_INVALID",
                         "unsupported artifact query", "artifact_queries");
        }
    }
    if ((intent.calibration_level == "calibrated" ||
         intent.calibration_level == "held_out_validated") &&
        std::find(intent.artifact_queries.begin(), intent.artifact_queries.end(),
                  "validation_report") == intent.artifact_queries.end()) {
        append_error(report, ErrorCategory::ContractViolation, "AGENT_VALIDATION_ARTIFACT_REQUIRED",
                     "calibrated or held-out claims require a validation_report query",
                     "artifact_queries");
    }
    if (intent.calibration_level == "calibrated" ||
        intent.calibration_level == "held_out_validated") {
        append_error(
            report, ErrorCategory::DependencyUnavailable,
            "AGENT_AUTHENTICATED_CALIBRATION_EVIDENCE_UNAVAILABLE",
            "structured Agent intents do not yet bind an authenticated calibration receipt or "
            "trusted collector registry entry, so calibrated and held-out claims are unavailable",
            "calibration_level/allowed_claim_scope");
    }
    std::error_code trace_error;
    const bool trace_regular = std::filesystem::is_regular_file(intent.trace_path, trace_error);
    if (trace_error || !trace_regular) {
        append_error(report, ErrorCategory::InvalidInput, "AGENT_TRACE_NOT_FOUND",
                     "trace_path must identify a readable file", "trace_path");
    } else {
        const std::uintmax_t size = std::filesystem::file_size(intent.trace_path, trace_error);
        if (trace_error || size > kMaximumAgentInputBytes) {
            append_error(report, ErrorCategory::InvalidInput, "AGENT_TRACE_FILE_TOO_LARGE",
                         "trace_path exceeds the 64 MiB Agent input limit", "trace_path");
        } else {
            validate_embedded_trace_provenance(intent, report);
        }
    }
    std::error_code topology_error;
    const bool topology_regular =
        std::filesystem::is_regular_file(intent.topology_path, topology_error);
    if (topology_error || !topology_regular) {
        append_error(report, ErrorCategory::InvalidInput, "AGENT_TOPOLOGY_NOT_FOUND",
                     "topology_path must identify a readable file", "topology_path");
    } else {
        const std::uintmax_t size =
            std::filesystem::file_size(intent.topology_path, topology_error);
        if (topology_error || size > kMaximumAgentInputBytes) {
            append_error(report, ErrorCategory::InvalidInput, "AGENT_TOPOLOGY_FILE_TOO_LARGE",
                         "topology_path exceeds the 64 MiB Agent input limit", "topology_path");
        }
    }
    return report.errors.empty();
}

std::string canonical_configuration(const StructuredAgentIntent &intent,
                                    const std::string &trace_digest,
                                    const std::string &topology_digest) {
    std::ostringstream out;
    out << "schema=" << intent.schema_version << "\nintent=" << intent.intent_id
        << "\naction=" << intent.action << "\nmode=" << intent.mode
        << "\nfrom=" << intent.from_subsystem << "\nto=" << intent.to_subsystem
        << "\ntrace=" << std::filesystem::weakly_canonical(intent.trace_path).generic_string()
        << "\ntrace_digest=" << trace_digest
        << "\ntopology=" << std::filesystem::weakly_canonical(intent.topology_path).generic_string()
        << "\ntopology_digest=" << topology_digest << "\ntrace_kind=" << intent.trace_kind
        << "\nsource_mode=" << intent.source_mode
        << "\ncalibration_level=" << intent.calibration_level
        << "\nallowed_claim_scope=" << intent.allowed_claim_scope
        << "\nfidelity_policy=" << intent.fidelity_policy << "\nartifacts=";
    for (const auto &query : intent.artifact_queries) {
        out << query << ";";
    }
    return out.str();
}

WindTunnelRunRequest make_run_request(const StructuredAgentIntent &intent) {
    WindTunnelRunRequest request;
    request.mode = execution_mode_from_string(intent.mode);
    request.from_subsystem = subsystem_id_from_string(intent.from_subsystem);
    request.to_subsystem = subsystem_id_from_string(intent.to_subsystem);
    request.trace_path = intent.trace_path;
    request.topology_path = intent.topology_path;
    request.trace_kind = intent.trace_kind;
    request.source_mode = intent.source_mode;
    request.calibration_level = intent.calibration_level;
    request.claim_scope = intent.allowed_claim_scope;
    request.fidelity_policy = intent.fidelity_policy;
    request.capture_mode = WindTunnelCaptureMode::Standard;
    for (const auto &query : intent.artifact_queries) {
        if (query == "metrics_report")
            request.artifact_request.metrics_report = true;
        if (query == "tail_cause_chain_report")
            request.artifact_request.tail_cause_chain_report = true;
        if (query == "execution_envelope")
            request.artifact_request.execution_envelope = true;
        if (query == "validation_report")
            request.artifact_request.validation_report = true;
        if (query == "design_space_report")
            request.artifact_request.design_space_report = true;
    }
    return request;
}

std::string errors_json(const std::vector<ContractError> &errors) {
    std::ostringstream out;
    out << "[";
    for (std::size_t index = 0; index < errors.size(); ++index) {
        if (index > 0)
            out << ",";
        const auto &error = errors[index];
        out << "{" << "\"category\":" << quote(Core::to_string(error.category)) << ","
            << "\"code\":" << quote(error.code) << "," << "\"message\":" << quote(error.message)
            << "," << "\"field_path\":" << quote(error.field_path) << "}";
    }
    out << "]";
    return out.str();
}

bool held_out_validation_complete(const std::string &payload_json) noexcept {
    try {
        const JsonValue root = JsonParser(payload_json).parse();
        if (!root.is_object()) {
            return false;
        }
        const JsonObject &object = root.as_object();
        const auto lane = object.find("validation_lane");
        const auto tier = object.find("evidence_tier");
        const auto gaps = object.find("open_gaps");
        return lane != object.end() && lane->second.is_string() &&
               lane->second.as_string() == "held_out_real_trace" && tier != object.end() &&
               tier->second.is_string() && tier->second.as_string() == "held_out_validation" &&
               gaps != object.end() && gaps->second.is_array() && gaps->second.as_array().empty();
    } catch (const std::exception &) {
        return false;
    }
}

} // namespace

AgentOrchestrationReport orchestrate_agent_intent_file(const std::string &path) noexcept {
    AgentOrchestrationReport report;
    report.status = "rejected";
    std::string path_digest = digest_text(path);
    std::string active_tool = "parse_intent";
    try {
        const std::string intent_text = read_text(path);
        path_digest = digest_text(intent_text);
        const StructuredAgentIntent intent = parse_intent(intent_text);
        report.intent_id = intent.intent_id;
        append_tool(report, "parse_intent", "passed", path_digest,
                    "StructuredAgentIntent:" + intent.intent_id);
        active_tool = "validate_constraints";
        if (!validate_intent(intent, report)) {
            append_tool(report, "validate_constraints", "rejected", digest_text(intent.intent_id),
                        report.errors.front().code);
            return report;
        }
        append_tool(report, "validate_constraints", "passed", digest_text(intent.intent_id),
                    "validated");

        active_tool = "freeze_configuration";
        const std::string trace_digest = digest_file(intent.trace_path, kMaximumAgentInputBytes);
        const std::string topology_digest =
            digest_file(intent.topology_path, kMaximumAgentInputBytes);
        const std::string frozen = canonical_configuration(intent, trace_digest, topology_digest);
        report.frozen_configuration_digest = digest_text(frozen);
        report.run_instance_id = intent.intent_id + "::" + report.frozen_configuration_digest;
        append_tool(report, "freeze_configuration", "passed", report.frozen_configuration_digest,
                    report.run_instance_id);

        active_tool = "execute_range";
        const WindTunnelRunRequest request = make_run_request(intent);
        const WindTunnelRunResult result = WindTunnelRunner().run(request);
        report.simulation_result_status = result.status;
        report.simulation_result_digest = digest_text(result.primary_report_json);
        const bool frozen_inputs_unchanged =
            digest_file(intent.trace_path, kMaximumAgentInputBytes) == trace_digest &&
            digest_file(intent.topology_path, kMaximumAgentInputBytes) == topology_digest;
        const bool unsupported_fidelity = result.error_code == "unsupported_fidelity_policy";
        append_tool(report, "execute_range",
                    result.status == "failed" || unsupported_fidelity || !frozen_inputs_unchanged
                        ? "failed"
                        : "passed",
                    report.frozen_configuration_digest,
                    "WindTunnelRunResult:" + report.simulation_result_digest);
        if (result.status == "failed" || unsupported_fidelity) {
            append_error(report,
                         unsupported_fidelity ? ErrorCategory::UnsupportedFeature
                                              : ErrorCategory::InternalFailure,
                         unsupported_fidelity ? "AGENT_FIDELITY_POLICY_UNSUPPORTED"
                                              : "AGENT_RANGE_EXECUTION_FAILED",
                         result.cause.empty() ? "range execution failed without a diagnostic cause"
                                              : result.cause,
                         "execute_range");
            report.status = "failed";
            return report;
        }
        if (!frozen_inputs_unchanged) {
            append_error(report, ErrorCategory::ContractViolation, "AGENT_FROZEN_INPUT_CHANGED",
                         "trace or topology content changed during the frozen run",
                         "trace_path/topology_path");
            report.status = "failed";
            return report;
        }

        active_tool = "query_artifacts";
        for (const auto &query : intent.artifact_queries) {
            AgentArtifactQueryResult artifact;
            artifact.artifact_id = query;
            const auto found =
                std::find_if(result.partial_artifacts.begin(), result.partial_artifacts.end(),
                             [&query](const WindTunnelArtifact &candidate) {
                                 return candidate.artifact_id == query;
                             });
            if (found == result.partial_artifacts.end()) {
                artifact.state = "missing";
                append_error(report, ErrorCategory::ContractViolation,
                             "AGENT_REQUESTED_ARTIFACT_MISSING",
                             "requested artifact was not returned by the range runner", query);
            } else {
                artifact.state = found->state;
                artifact.payload_digest = digest_text(found->payload_json);
                if (found->state != "ready") {
                    append_error(report, ErrorCategory::ContractViolation,
                                 "AGENT_REQUESTED_ARTIFACT_NOT_READY",
                                 "requested artifact did not reach ready state", query);
                }
                if (query == "validation_report" &&
                    intent.calibration_level == "held_out_validated" &&
                    !held_out_validation_complete(found->payload_json)) {
                    append_error(report, ErrorCategory::ContractViolation,
                                 "AGENT_HELD_OUT_EVIDENCE_INCOMPLETE",
                                 "requested held-out evidence did not pass its validation gates",
                                 "validation_report.evidence_tier");
                }
            }
            report.artifact_results.push_back(std::move(artifact));
        }
        append_tool(report, "query_artifacts", report.errors.empty() ? "passed" : "failed",
                    report.simulation_result_digest,
                    "artifact_count=" + std::to_string(report.artifact_results.size()));
        report.status = report.errors.empty() ? "completed" : "failed";
    } catch (const std::exception &error) {
        if (active_tool == "parse_intent") {
            append_error(report, ErrorCategory::InvalidInput, "AGENT_INTENT_PARSE_FAILED",
                         error.what(), path);
            append_tool(report, "parse_intent", "rejected", path_digest,
                        "AGENT_INTENT_PARSE_FAILED");
        } else if (active_tool == "validate_constraints") {
            append_error(report, ErrorCategory::InvalidInput, "AGENT_INTENT_VALIDATION_FAILED",
                         error.what(), "intent");
            append_tool(report, "validate_constraints", "rejected", path_digest,
                        "AGENT_INTENT_VALIDATION_FAILED");
        } else if (active_tool == "freeze_configuration") {
            report.status = "failed";
            append_error(report, ErrorCategory::ContractViolation,
                         "AGENT_CONFIGURATION_FREEZE_FAILED", error.what(),
                         "trace_path/topology_path");
            append_tool(report, "freeze_configuration", "failed", path_digest,
                        "AGENT_CONFIGURATION_FREEZE_FAILED");
        } else if (active_tool == "execute_range") {
            report.status = "failed";
            append_error(report, ErrorCategory::InternalFailure, "AGENT_RANGE_EXECUTION_EXCEPTION",
                         error.what(), "execute_range");
            append_tool(report, "execute_range", "failed", report.frozen_configuration_digest,
                        "AGENT_RANGE_EXECUTION_EXCEPTION");
        } else {
            report.status = "failed";
            append_error(report, ErrorCategory::ContractViolation, "AGENT_ARTIFACT_QUERY_FAILED",
                         error.what(), "artifact_queries");
            append_tool(report, "query_artifacts", "failed", report.simulation_result_digest,
                        "AGENT_ARTIFACT_QUERY_FAILED");
        }
    }
    return report;
}

std::string to_json(const AgentOrchestrationReport &report) {
    std::ostringstream out;
    out << "{" << "\"schema_version\":" << quote(report.schema_version) << ","
        << "\"intent_id\":" << quote(report.intent_id) << ","
        << "\"status\":" << quote(report.status) << ","
        << "\"run_instance_id\":" << quote(report.run_instance_id) << ","
        << "\"frozen_configuration_digest\":" << quote(report.frozen_configuration_digest) << ","
        << "\"simulation_result_status\":" << quote(report.simulation_result_status) << ","
        << "\"simulation_result_digest\":" << quote(report.simulation_result_digest) << ","
        << "\"tool_calls\":[";
    for (std::size_t index = 0; index < report.tool_calls.size(); ++index) {
        if (index > 0)
            out << ",";
        const auto &call = report.tool_calls[index];
        out << "{" << "\"sequence\":" << call.sequence << ","
            << "\"tool_name\":" << quote(call.tool_name) << ","
            << "\"status\":" << quote(call.status) << ","
            << "\"input_digest\":" << quote(call.input_digest) << ","
            << "\"output_reference\":" << quote(call.output_reference) << "}";
    }
    out << "]," << "\"artifact_results\":[";
    for (std::size_t index = 0; index < report.artifact_results.size(); ++index) {
        if (index > 0)
            out << ",";
        const auto &artifact = report.artifact_results[index];
        out << "{" << "\"artifact_id\":" << quote(artifact.artifact_id) << ","
            << "\"state\":" << quote(artifact.state) << ","
            << "\"payload_digest\":" << quote(artifact.payload_digest) << "}";
    }
    out << "]," << "\"errors\":" << errors_json(report.errors) << "}";
    return out.str();
}

} // namespace Core
} // namespace TileSim
