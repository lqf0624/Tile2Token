#include "Core/PlatformContracts.h"

#include "Core/JsonValue.h"
#include "Core/TextSupport.h"

#include <set>
#include <sstream>
#include <stdexcept>

namespace TileSim {
namespace Core {

namespace {

std::string quote(const std::string &value) {
    return "\"" + escape_json_string(value) + "\"";
}

std::string string_array_json(const std::vector<std::string> &values) {
    std::ostringstream output;
    output << "[";
    for (std::size_t index = 0; index < values.size(); ++index) {
        if (index > 0) {
            output << ",";
        }
        output << quote(values[index]);
    }
    output << "]";
    return output.str();
}

std::string header_json(const ContractHeader &header) {
    std::ostringstream output;
    output << "{"
           << "\"schema_version\":" << quote(header.schema_version) << ","
           << "\"contract_kind\":" << quote(header.contract_kind) << ","
           << "\"object_id\":" << quote(header.object_id) << ","
           << "\"source_mode\":" << quote(to_string(header.source_mode)) << ","
           << "\"gpu_participation_mode\":" << quote(to_string(header.gpu_participation_mode))
           << ","
           << "\"fidelity_tier\":" << quote(to_string(header.fidelity_tier)) << ","
           << "\"evidence_grade\":" << quote(to_string(header.evidence_grade)) << "}";
    return output.str();
}

std::string errors_json(const std::vector<ContractError> &errors) {
    std::ostringstream output;
    output << "[";
    for (std::size_t index = 0; index < errors.size(); ++index) {
        if (index > 0) {
            output << ",";
        }
        const auto &error = errors[index];
        output << "{"
               << "\"category\":" << quote(to_string(error.category)) << ","
               << "\"code\":" << quote(error.code) << ","
               << "\"message\":" << quote(error.message) << ","
               << "\"field_path\":" << quote(error.field_path) << ","
               << "\"retriable\":" << (error.retriable ? "true" : "false") << "}";
    }
    output << "]";
    return output.str();
}

std::string contract_result_json(const ContractResult &result) {
    return "{\"status\":" + quote(to_string(result.status)) +
           ",\"errors\":" + errors_json(result.errors) + "}";
}

const JsonObject *require_object_member(const JsonObject &object, const std::string &key) {
    const auto it = object.find(key);
    if (it == object.end() || !it->second.is_object()) {
        throw std::invalid_argument("missing object field: " + key);
    }
    return &it->second.as_object();
}

const JsonArray *require_array_member(const JsonObject &object, const std::string &key) {
    const auto it = object.find(key);
    if (it == object.end() || !it->second.is_array()) {
        throw std::invalid_argument("missing array field: " + key);
    }
    return &it->second.as_array();
}

std::string require_string(const JsonObject &object, const std::string &key) {
    const auto it = object.find(key);
    if (it == object.end() || !it->second.is_string()) {
        throw std::invalid_argument("missing string field: " + key);
    }
    return it->second.as_string();
}

uint64_t require_uint64_string(const JsonObject &object, const std::string &key) {
    const std::string value = require_string(object, key);
    std::size_t consumed = 0;
    const uint64_t parsed = std::stoull(value, &consumed);
    if (consumed != value.size()) {
        throw std::invalid_argument("invalid uint64 string field: " + key);
    }
    return parsed;
}

GpuParticipationMode gpu_mode_from_string(const std::string &value) {
    if (value == "gpu_free")
        return GpuParticipationMode::GpuFree;
    if (value == "gpu_assisted_trace")
        return GpuParticipationMode::GpuAssistedTrace;
    if (value == "gpu_in_loop")
        return GpuParticipationMode::GpuInLoop;
    throw std::invalid_argument("unknown gpu participation mode: " + value);
}

EvidenceGrade evidence_grade_from_string(const std::string &value) {
    if (value == "synthetic_consistency")
        return EvidenceGrade::SyntheticConsistency;
    if (value == "compatibility_cross_check")
        return EvidenceGrade::CompatibilityCrossCheck;
    if (value == "real_calibration")
        return EvidenceGrade::RealCalibration;
    if (value == "held_out_real_validation")
        return EvidenceGrade::HeldOutRealValidation;
    throw std::invalid_argument("unknown evidence grade: " + value);
}

ErrorCategory error_category_from_string(const std::string &value) {
    if (value == "invalid_input")
        return ErrorCategory::InvalidInput;
    if (value == "unsupported_feature")
        return ErrorCategory::UnsupportedFeature;
    if (value == "dependency_unavailable")
        return ErrorCategory::DependencyUnavailable;
    if (value == "contract_violation")
        return ErrorCategory::ContractViolation;
    if (value == "internal_failure")
        return ErrorCategory::InternalFailure;
    throw std::invalid_argument("unknown error category: " + value);
}

ResultStatus result_status_from_string(const std::string &value) {
    if (value == "succeeded")
        return ResultStatus::Succeeded;
    if (value == "rejected")
        return ResultStatus::Rejected;
    if (value == "failed")
        return ResultStatus::Failed;
    if (value == "unsupported")
        return ResultStatus::Unsupported;
    throw std::invalid_argument("unknown result status: " + value);
}

FidelityTier checked_fidelity_tier_from_string(const std::string &value) {
    if (value == "analytical")
        return FidelityTier::Analytical;
    if (value == "des")
        return FidelityTier::DES;
    if (value == "cycle")
        return FidelityTier::Cycle;
    throw std::invalid_argument("unknown fidelity tier: " + value);
}

TimeUnit time_unit_from_string(const std::string &value) {
    if (value == "ps")
        return TimeUnit::Picosecond;
    throw std::invalid_argument("unknown time unit: " + value);
}

ByteUnit byte_unit_from_string(const std::string &value) {
    if (value == "byte")
        return ByteUnit::Byte;
    throw std::invalid_argument("unknown byte unit: " + value);
}

ContractHeader parse_header(const JsonObject &object) {
    ContractHeader header;
    header.schema_version = require_string(object, "schema_version");
    header.contract_kind = require_string(object, "contract_kind");
    header.object_id = require_string(object, "object_id");
    header.source_mode = trace_source_mode_from_string(require_string(object, "source_mode"));
    if (header.source_mode == TraceSourceMode::Unknown) {
        throw std::invalid_argument("unknown trace source mode");
    }
    header.gpu_participation_mode =
        gpu_mode_from_string(require_string(object, "gpu_participation_mode"));
    header.fidelity_tier =
        checked_fidelity_tier_from_string(require_string(object, "fidelity_tier"));
    header.evidence_grade = evidence_grade_from_string(require_string(object, "evidence_grade"));
    return header;
}

ContractResult parse_contract_result(const JsonObject &object) {
    ContractResult result;
    result.status = result_status_from_string(require_string(object, "status"));
    for (const auto &value : *require_array_member(object, "errors")) {
        if (!value.is_object()) {
            throw std::invalid_argument("contract error entry must be an object");
        }
        const auto &error_object = value.as_object();
        ContractError error;
        error.category = error_category_from_string(require_string(error_object, "category"));
        error.code = require_string(error_object, "code");
        error.message = require_string(error_object, "message");
        error.field_path = require_string(error_object, "field_path");
        error.retriable = get_bool(error_object, "retriable", false);
        result.errors.push_back(error);
    }
    return result;
}

void append_issue(ContractResult &result, const std::string &code, const std::string &message,
                  const std::string &field_path) {
    result.errors.push_back({ErrorCategory::ContractViolation, code, message, field_path, false});
}

void validate_header(ContractResult &result, const ContractHeader &header,
                     const std::string &expected_kind, const std::string &field_path) {
    if (header.schema_version != kPlatformContractSchemaVersion) {
        append_issue(result, "schema_version_mismatch", "unsupported contract schema version",
                     field_path + ".schema_version");
    }
    if (header.contract_kind != expected_kind) {
        append_issue(result, "contract_kind_mismatch", "unexpected contract kind",
                     field_path + ".contract_kind");
    }
    if (header.object_id.empty()) {
        append_issue(result, "object_id_empty", "object identity must not be empty",
                     field_path + ".object_id");
    }
    if (header.source_mode == TraceSourceMode::Unknown) {
        append_issue(result, "source_mode_unknown", "trace source mode must be explicit",
                     field_path + ".source_mode");
    }
}

} // namespace

bool ContractResult::succeeded() const noexcept {
    return status == ResultStatus::Succeeded && errors.empty();
}

ContractResult contract_success() {
    ContractResult result;
    result.status = ResultStatus::Succeeded;
    return result;
}

ContractResult contract_fail_closed(const ErrorCategory category, const std::string &code,
                                    const std::string &message, const std::string &field_path,
                                    const bool retriable) {
    ContractResult result;
    result.status = ResultStatus::Failed;
    result.errors.push_back({category, code, message, field_path, retriable});
    return result;
}

std::string to_string(const TimeUnit value) {
    switch (value) {
    case TimeUnit::Picosecond:
        return "ps";
    }
    return "ps";
}

std::string to_string(const ByteUnit value) {
    switch (value) {
    case ByteUnit::Byte:
        return "byte";
    }
    return "byte";
}

std::string to_string(const GpuParticipationMode value) {
    switch (value) {
    case GpuParticipationMode::GpuFree:
        return "gpu_free";
    case GpuParticipationMode::GpuAssistedTrace:
        return "gpu_assisted_trace";
    case GpuParticipationMode::GpuInLoop:
        return "gpu_in_loop";
    }
    return "gpu_free";
}

std::string to_string(const EvidenceGrade value) {
    switch (value) {
    case EvidenceGrade::SyntheticConsistency:
        return "synthetic_consistency";
    case EvidenceGrade::CompatibilityCrossCheck:
        return "compatibility_cross_check";
    case EvidenceGrade::RealCalibration:
        return "real_calibration";
    case EvidenceGrade::HeldOutRealValidation:
        return "held_out_real_validation";
    }
    return "synthetic_consistency";
}

std::string to_string(const ErrorCategory value) {
    switch (value) {
    case ErrorCategory::InvalidInput:
        return "invalid_input";
    case ErrorCategory::UnsupportedFeature:
        return "unsupported_feature";
    case ErrorCategory::DependencyUnavailable:
        return "dependency_unavailable";
    case ErrorCategory::ContractViolation:
        return "contract_violation";
    case ErrorCategory::InternalFailure:
        return "internal_failure";
    }
    return "internal_failure";
}

std::string to_string(const ResultStatus value) {
    switch (value) {
    case ResultStatus::Succeeded:
        return "succeeded";
    case ResultStatus::Rejected:
        return "rejected";
    case ResultStatus::Failed:
        return "failed";
    case ResultStatus::Unsupported:
        return "unsupported";
    }
    return "failed";
}

std::string to_string(const TargetStateDomain value) {
    switch (value) {
    case TargetStateDomain::RequestQueue:
        return "request_queue";
    case TargetStateDomain::LogicalCachePolicy:
        return "logical_cache_policy";
    case TargetStateDomain::PhysicalCacheResidency:
        return "physical_cache_residency";
    case TargetStateDomain::ExecutionProgress:
        return "execution_progress";
    case TargetStateDomain::DeviceResources:
        return "device_resources";
    case TargetStateDomain::CollectiveProgress:
        return "collective_progress";
    case TargetStateDomain::NetworkResources:
        return "network_resources";
    case TargetStateDomain::GlobalTimeline:
        return "global_timeline";
    case TargetStateDomain::MetricsAndAttribution:
        return "metrics_and_attribution";
    }
    return "global_timeline";
}

std::string to_string(const StateOwner value) {
    switch (value) {
    case StateOwner::InferenceRuntime:
        return "inference_runtime";
    case StateOwner::KvCacheModel:
        return "kv_cache_model";
    case StateOwner::ExecutionSemantics:
        return "execution_semantics";
    case StateOwner::DevicePerformanceModel:
        return "device_performance_model";
    case StateOwner::CollectiveSemantics:
        return "collective_semantics";
    case StateOwner::NetworkHardwareResources:
        return "network_hardware_resources";
    case StateOwner::SimulationKernel:
        return "simulation_kernel";
    case StateOwner::CalibrationValidationAttribution:
        return "calibration_validation_attribution";
    }
    return "simulation_kernel";
}

StateOwner state_owner(const TargetStateDomain domain) {
    switch (domain) {
    case TargetStateDomain::RequestQueue:
    case TargetStateDomain::LogicalCachePolicy:
        return StateOwner::InferenceRuntime;
    case TargetStateDomain::PhysicalCacheResidency:
        return StateOwner::KvCacheModel;
    case TargetStateDomain::ExecutionProgress:
        return StateOwner::ExecutionSemantics;
    case TargetStateDomain::DeviceResources:
        return StateOwner::DevicePerformanceModel;
    case TargetStateDomain::CollectiveProgress:
        return StateOwner::CollectiveSemantics;
    case TargetStateDomain::NetworkResources:
        return StateOwner::NetworkHardwareResources;
    case TargetStateDomain::GlobalTimeline:
        return StateOwner::SimulationKernel;
    case TargetStateDomain::MetricsAndAttribution:
        return StateOwner::CalibrationValidationAttribution;
    }
    return StateOwner::SimulationKernel;
}

std::vector<std::pair<TargetStateDomain, StateOwner>> canonical_state_ownership() {
    return {
        {TargetStateDomain::RequestQueue, state_owner(TargetStateDomain::RequestQueue)},
        {TargetStateDomain::LogicalCachePolicy, state_owner(TargetStateDomain::LogicalCachePolicy)},
        {TargetStateDomain::PhysicalCacheResidency,
         state_owner(TargetStateDomain::PhysicalCacheResidency)},
        {TargetStateDomain::ExecutionProgress, state_owner(TargetStateDomain::ExecutionProgress)},
        {TargetStateDomain::DeviceResources, state_owner(TargetStateDomain::DeviceResources)},
        {TargetStateDomain::CollectiveProgress, state_owner(TargetStateDomain::CollectiveProgress)},
        {TargetStateDomain::NetworkResources, state_owner(TargetStateDomain::NetworkResources)},
        {TargetStateDomain::GlobalTimeline, state_owner(TargetStateDomain::GlobalTimeline)},
        {TargetStateDomain::MetricsAndAttribution,
         state_owner(TargetStateDomain::MetricsAndAttribution)}};
}

ContractResult validate_platform_contract_bundle(const PlatformContractBundle &bundle) {
    ContractResult result = contract_success();
    if (bundle.schema_version != kPlatformContractSchemaVersion) {
        append_issue(result, "bundle_schema_version_mismatch",
                     "unsupported platform contract bundle version", "schema_version");
    }

    validate_header(result, bundle.request.header, "request", "request.header");
    validate_header(result, bundle.engine_decision.header, "engine_decision",
                    "engine_decision.header");
    validate_header(result, bundle.model_execution_call.header, "model_execution_call",
                    "model_execution_call.header");
    validate_header(result, bundle.execution_fragment.header, "execution_fragment",
                    "execution_fragment.header");
    validate_header(result, bundle.resource_operation.header, "resource_operation",
                    "resource_operation.header");
    validate_header(result, bundle.communication_demand.header, "communication_demand",
                    "communication_demand.header");
    validate_header(result, bundle.simulation_event.header, "simulation_event",
                    "simulation_event.header");
    validate_header(result, bundle.run_configuration.header, "run_configuration",
                    "run_configuration.header");
    validate_header(result, bundle.simulation_result.header, "simulation_result",
                    "simulation_result.header");

    if (bundle.request.request_id.empty() || bundle.request.model_id.empty()) {
        append_issue(result, "request_identity_incomplete",
                     "request and model identities are required", "request");
    }
    if (bundle.engine_decision.request_id != bundle.request.request_id) {
        append_issue(result, "decision_request_mismatch",
                     "engine decision must reference the request contract",
                     "engine_decision.request_id");
    }
    if (bundle.model_execution_call.decision_id != bundle.engine_decision.decision_id ||
        bundle.model_execution_call.request_id != bundle.request.request_id) {
        append_issue(result, "model_call_reference_mismatch",
                     "model execution call references are inconsistent", "model_execution_call");
    }
    if (bundle.execution_fragment.model_execution_call_id != bundle.model_execution_call.call_id) {
        append_issue(result, "fragment_call_mismatch",
                     "execution fragment must reference its model execution call",
                     "execution_fragment.model_execution_call_id");
    }
    if (bundle.execution_fragment.partition_reference.empty()) {
        append_issue(result, "partition_reference_empty",
                     "execution fragment requires a Tile-granularity partition reference",
                     "execution_fragment.partition_reference");
    }
    if (bundle.resource_operation.fragment_id != bundle.execution_fragment.fragment_id) {
        append_issue(result, "resource_fragment_mismatch",
                     "resource operation must reference its execution fragment",
                     "resource_operation.fragment_id");
    }
    if (bundle.communication_demand.resource_operation_id !=
        bundle.resource_operation.operation_id) {
        append_issue(result, "communication_resource_mismatch",
                     "communication demand must reference its resource operation",
                     "communication_demand.resource_operation_id");
    }
    if (bundle.communication_demand.source_endpoint.empty() ||
        bundle.communication_demand.destination_endpoint.empty()) {
        append_issue(result, "communication_endpoint_empty",
                     "communication demand endpoints are required", "communication_demand");
    }
    if (bundle.simulation_event.subject_id.empty()) {
        append_issue(result, "event_subject_empty", "simulation event subject is required",
                     "simulation_event.subject_id");
    }
    if (bundle.run_configuration.run_id.empty() ||
        bundle.simulation_result.run_id != bundle.run_configuration.run_id) {
        append_issue(result, "run_identity_mismatch",
                     "run configuration and result must share one run identity", "run_id");
    }
    if (bundle.simulation_result.result.status == ResultStatus::Succeeded &&
        !bundle.simulation_result.result.errors.empty()) {
        append_issue(result, "successful_result_has_errors",
                     "successful result cannot contain errors", "simulation_result.result");
    }
    if (bundle.simulation_result.result.status != ResultStatus::Succeeded &&
        bundle.simulation_result.result.errors.empty()) {
        append_issue(result, "failed_result_missing_error",
                     "non-success result must fail closed with at least one error",
                     "simulation_result.result");
    }

    std::set<TargetStateDomain> unique_domains;
    for (const auto &entry : canonical_state_ownership()) {
        if (!unique_domains.insert(entry.first).second) {
            append_issue(result, "duplicate_state_domain_owner",
                         "target state domain has multiple ownership entries", "state_ownership");
        }
    }

    if (!result.errors.empty()) {
        result.status = ResultStatus::Failed;
    }
    return result;
}

std::string serialize_platform_contract_bundle(const PlatformContractBundle &bundle) {
    std::ostringstream output;
    output << "{"
           << "\"schema_version\":" << quote(bundle.schema_version) << ","
           << "\"request\":{"
           << "\"header\":" << header_json(bundle.request.header) << ","
           << "\"request_id\":" << quote(bundle.request.request_id) << ","
           << "\"model_id\":" << quote(bundle.request.model_id) << ","
           << "\"arrival_time_ps\":" << quote(std::to_string(bundle.request.arrival_time_ps))
           << "},"
           << "\"engine_decision\":{"
           << "\"header\":" << header_json(bundle.engine_decision.header) << ","
           << "\"decision_id\":" << quote(bundle.engine_decision.decision_id) << ","
           << "\"request_id\":" << quote(bundle.engine_decision.request_id) << ","
           << "\"decision_kind\":" << quote(bundle.engine_decision.decision_kind) << "},"
           << "\"model_execution_call\":{"
           << "\"header\":" << header_json(bundle.model_execution_call.header) << ","
           << "\"call_id\":" << quote(bundle.model_execution_call.call_id) << ","
           << "\"decision_id\":" << quote(bundle.model_execution_call.decision_id) << ","
           << "\"request_id\":" << quote(bundle.model_execution_call.request_id) << "},"
           << "\"execution_fragment\":{"
           << "\"header\":" << header_json(bundle.execution_fragment.header) << ","
           << "\"fragment_id\":" << quote(bundle.execution_fragment.fragment_id) << ","
           << "\"model_execution_call_id\":"
           << quote(bundle.execution_fragment.model_execution_call_id) << ","
           << "\"partition_reference\":" << quote(bundle.execution_fragment.partition_reference)
           << ","
           << "\"dependency_fragment_ids\":"
           << string_array_json(bundle.execution_fragment.dependency_fragment_ids) << "},"
           << "\"resource_operation\":{"
           << "\"header\":" << header_json(bundle.resource_operation.header) << ","
           << "\"operation_id\":" << quote(bundle.resource_operation.operation_id) << ","
           << "\"fragment_id\":" << quote(bundle.resource_operation.fragment_id) << ","
           << "\"resource_kind\":" << quote(bundle.resource_operation.resource_kind) << ","
           << "\"bytes\":" << quote(std::to_string(bundle.resource_operation.bytes)) << "},"
           << "\"communication_demand\":{"
           << "\"header\":" << header_json(bundle.communication_demand.header) << ","
           << "\"demand_id\":" << quote(bundle.communication_demand.demand_id) << ","
           << "\"resource_operation_id\":"
           << quote(bundle.communication_demand.resource_operation_id) << ","
           << "\"source_endpoint\":" << quote(bundle.communication_demand.source_endpoint) << ","
           << "\"destination_endpoint\":" << quote(bundle.communication_demand.destination_endpoint)
           << ","
           << "\"bytes\":" << quote(std::to_string(bundle.communication_demand.bytes)) << "},"
           << "\"simulation_event\":{"
           << "\"header\":" << header_json(bundle.simulation_event.header) << ","
           << "\"event_id\":" << quote(bundle.simulation_event.event_id) << ","
           << "\"subject_id\":" << quote(bundle.simulation_event.subject_id) << ","
           << "\"event_kind\":" << quote(bundle.simulation_event.event_kind) << ","
           << "\"event_time_ps\":" << quote(std::to_string(bundle.simulation_event.event_time_ps))
           << ","
           << "\"dependency_event_ids\":"
           << string_array_json(bundle.simulation_event.dependency_event_ids) << "},"
           << "\"run_configuration\":{"
           << "\"header\":" << header_json(bundle.run_configuration.header) << ","
           << "\"run_id\":" << quote(bundle.run_configuration.run_id) << ","
           << "\"time_unit\":" << quote(to_string(bundle.run_configuration.time_unit)) << ","
           << "\"byte_unit\":" << quote(to_string(bundle.run_configuration.byte_unit)) << "},"
           << "\"simulation_result\":{"
           << "\"header\":" << header_json(bundle.simulation_result.header) << ","
           << "\"run_id\":" << quote(bundle.simulation_result.run_id) << ","
           << "\"result\":" << contract_result_json(bundle.simulation_result.result) << ","
           << "\"output_artifact_ids\":"
           << string_array_json(bundle.simulation_result.output_artifact_ids) << "}"
           << "}";
    return output.str();
}

PlatformContractParseResult parse_platform_contract_bundle(const std::string &json) noexcept {
    PlatformContractParseResult parsed;
    parsed.result =
        contract_fail_closed(ErrorCategory::InvalidInput, "contract_parse_not_completed",
                             "platform contract bundle parsing did not complete");
    try {
        const JsonValue root = JsonParser(json).parse();
        if (!root.is_object()) {
            throw std::invalid_argument("platform contract bundle root must be an object");
        }
        const JsonObject &object = root.as_object();
        PlatformContractBundle bundle;
        bundle.schema_version = require_string(object, "schema_version");

        const auto *request = require_object_member(object, "request");
        bundle.request.header = parse_header(*require_object_member(*request, "header"));
        bundle.request.request_id = require_string(*request, "request_id");
        bundle.request.model_id = require_string(*request, "model_id");
        bundle.request.arrival_time_ps = require_uint64_string(*request, "arrival_time_ps");

        const auto *decision = require_object_member(object, "engine_decision");
        bundle.engine_decision.header = parse_header(*require_object_member(*decision, "header"));
        bundle.engine_decision.decision_id = require_string(*decision, "decision_id");
        bundle.engine_decision.request_id = require_string(*decision, "request_id");
        bundle.engine_decision.decision_kind = require_string(*decision, "decision_kind");

        const auto *call = require_object_member(object, "model_execution_call");
        bundle.model_execution_call.header = parse_header(*require_object_member(*call, "header"));
        bundle.model_execution_call.call_id = require_string(*call, "call_id");
        bundle.model_execution_call.decision_id = require_string(*call, "decision_id");
        bundle.model_execution_call.request_id = require_string(*call, "request_id");

        const auto *fragment = require_object_member(object, "execution_fragment");
        bundle.execution_fragment.header =
            parse_header(*require_object_member(*fragment, "header"));
        bundle.execution_fragment.fragment_id = require_string(*fragment, "fragment_id");
        bundle.execution_fragment.model_execution_call_id =
            require_string(*fragment, "model_execution_call_id");
        bundle.execution_fragment.partition_reference =
            require_string(*fragment, "partition_reference");
        bundle.execution_fragment.dependency_fragment_ids =
            get_string_array(*fragment, "dependency_fragment_ids");

        const auto *resource = require_object_member(object, "resource_operation");
        bundle.resource_operation.header =
            parse_header(*require_object_member(*resource, "header"));
        bundle.resource_operation.operation_id = require_string(*resource, "operation_id");
        bundle.resource_operation.fragment_id = require_string(*resource, "fragment_id");
        bundle.resource_operation.resource_kind = require_string(*resource, "resource_kind");
        bundle.resource_operation.bytes = require_uint64_string(*resource, "bytes");

        const auto *communication = require_object_member(object, "communication_demand");
        bundle.communication_demand.header =
            parse_header(*require_object_member(*communication, "header"));
        bundle.communication_demand.demand_id = require_string(*communication, "demand_id");
        bundle.communication_demand.resource_operation_id =
            require_string(*communication, "resource_operation_id");
        bundle.communication_demand.source_endpoint =
            require_string(*communication, "source_endpoint");
        bundle.communication_demand.destination_endpoint =
            require_string(*communication, "destination_endpoint");
        bundle.communication_demand.bytes = require_uint64_string(*communication, "bytes");

        const auto *event = require_object_member(object, "simulation_event");
        bundle.simulation_event.header = parse_header(*require_object_member(*event, "header"));
        bundle.simulation_event.event_id = require_string(*event, "event_id");
        bundle.simulation_event.subject_id = require_string(*event, "subject_id");
        bundle.simulation_event.event_kind = require_string(*event, "event_kind");
        bundle.simulation_event.event_time_ps = require_uint64_string(*event, "event_time_ps");
        bundle.simulation_event.dependency_event_ids =
            get_string_array(*event, "dependency_event_ids");

        const auto *run = require_object_member(object, "run_configuration");
        bundle.run_configuration.header = parse_header(*require_object_member(*run, "header"));
        bundle.run_configuration.run_id = require_string(*run, "run_id");
        bundle.run_configuration.time_unit =
            time_unit_from_string(require_string(*run, "time_unit"));
        bundle.run_configuration.byte_unit =
            byte_unit_from_string(require_string(*run, "byte_unit"));

        const auto *result = require_object_member(object, "simulation_result");
        bundle.simulation_result.header = parse_header(*require_object_member(*result, "header"));
        bundle.simulation_result.run_id = require_string(*result, "run_id");
        bundle.simulation_result.result =
            parse_contract_result(*require_object_member(*result, "result"));
        bundle.simulation_result.output_artifact_ids =
            get_string_array(*result, "output_artifact_ids");

        parsed.bundle = bundle;
        parsed.result = validate_platform_contract_bundle(parsed.bundle);
        return parsed;
    } catch (const std::exception &error) {
        parsed.result = contract_fail_closed(ErrorCategory::InvalidInput, "contract_parse_failed",
                                             error.what());
        return parsed;
    }
}

} // namespace Core
} // namespace TileSim
