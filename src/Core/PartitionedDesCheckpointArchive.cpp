#include "Core/PartitionedDesCheckpointArchive.h"

#include "Core/JsonValue.h"
#include "Core/TextSupport.h"

#include <algorithm>
#include <charconv>
#include <filesystem>
#include <iomanip>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <system_error>

namespace TileSim {
namespace Core {
namespace {

ContractResult archive_failure(const std::string &code, const std::string &message,
                               const std::string &field = {}) {
    return contract_fail_closed(ErrorCategory::ContractViolation, code, message, field);
}

PartitionedDesCheckpointArchiveResult
failed_archive(const std::string &code, const std::string &message, const std::string &field = {}) {
    PartitionedDesCheckpointArchiveResult result;
    result.result = archive_failure(code, message, field);
    return result;
}

uint64_t fnv1a(const std::string &value, uint64_t hash = 1469598103934665603ULL) {
    for (const unsigned char byte : value) {
        hash ^= byte;
        hash *= 1099511628211ULL;
    }
    return hash;
}

std::string digest_text(const std::string &value) {
    std::ostringstream out;
    out << std::hex << std::setw(16) << std::setfill('0') << fnv1a(value);
    return out.str();
}

std::string digest_hash(const uint64_t hash) {
    std::ostringstream out;
    out << std::hex << std::setw(16) << std::setfill('0') << hash;
    return out.str();
}

bool same_provenance(const TraceProvenance &lhs, const TraceProvenance &rhs) {
    return lhs.source_mode == rhs.source_mode && lhs.calibration_level == rhs.calibration_level &&
           lhs.allowed_claim_scope == rhs.allowed_claim_scope && lhs.source_id == rhs.source_id &&
           lhs.generation_path == rhs.generation_path &&
           lhs.capture_or_generation_time == rhs.capture_or_generation_time &&
           lhs.upstream_tooling == rhs.upstream_tooling && lhs.trace_kind == rhs.trace_kind &&
           lhs.notes == rhs.notes;
}

bool compatible_provenance(const TraceProvenance &provenance) {
    if (provenance.source_mode == TraceSourceMode::SyntheticTrace) {
        return provenance.calibration_level == CalibrationLevel::Uncalibrated &&
               (provenance.allowed_claim_scope == AllowedClaimScope::Exploratory ||
                provenance.allowed_claim_scope == AllowedClaimScope::Comparative);
    }
    if (provenance.source_mode == TraceSourceMode::CompatibilityHarnessTrace) {
        return (provenance.calibration_level == CalibrationLevel::Uncalibrated ||
                provenance.calibration_level == CalibrationLevel::PartiallyCalibrated) &&
               (provenance.allowed_claim_scope == AllowedClaimScope::Exploratory ||
                provenance.allowed_claim_scope == AllowedClaimScope::Comparative);
    }
    if (provenance.source_mode != TraceSourceMode::RealTrace) {
        return false;
    }
    if (provenance.calibration_level == CalibrationLevel::Uncalibrated) {
        return provenance.allowed_claim_scope == AllowedClaimScope::Exploratory;
    }
    if (provenance.calibration_level == CalibrationLevel::PartiallyCalibrated) {
        return provenance.allowed_claim_scope == AllowedClaimScope::Comparative;
    }
    if (provenance.calibration_level == CalibrationLevel::Calibrated) {
        return provenance.allowed_claim_scope == AllowedClaimScope::CalibratedPrediction;
    }
    return provenance.calibration_level == CalibrationLevel::HeldOutValidated &&
           provenance.allowed_claim_scope == AllowedClaimScope::HeldOutValidation;
}

bool compatible_event_evidence_grade(const TraceProvenance &provenance, const EvidenceGrade grade) {
    if (provenance.source_mode == TraceSourceMode::SyntheticTrace) {
        return grade == EvidenceGrade::SyntheticConsistency;
    }
    if (provenance.source_mode == TraceSourceMode::CompatibilityHarnessTrace) {
        return grade == EvidenceGrade::CompatibilityCrossCheck;
    }
    if (provenance.source_mode != TraceSourceMode::RealTrace) {
        return false;
    }
    if (provenance.calibration_level == CalibrationLevel::HeldOutValidated &&
        provenance.allowed_claim_scope == AllowedClaimScope::HeldOutValidation) {
        return grade == EvidenceGrade::HeldOutRealValidation;
    }
    if ((provenance.calibration_level == CalibrationLevel::PartiallyCalibrated ||
         provenance.calibration_level == CalibrationLevel::Calibrated) &&
        (provenance.allowed_claim_scope == AllowedClaimScope::Comparative ||
         provenance.allowed_claim_scope == AllowedClaimScope::CalibratedPrediction)) {
        return grade == EvidenceGrade::RealCalibration;
    }
    return provenance.calibration_level == CalibrationLevel::Uncalibrated &&
           provenance.allowed_claim_scope == AllowedClaimScope::Exploratory &&
           grade == EvidenceGrade::SyntheticConsistency;
}

std::string string_array_json(const std::vector<std::string> &values) {
    std::ostringstream out;
    out << '[';
    for (size_t index = 0; index < values.size(); ++index) {
        if (index != 0) {
            out << ',';
        }
        out << '"' << escape_json_string(values[index]) << '"';
    }
    out << ']';
    return out.str();
}

bool consume_budget(size_t &remaining, const size_t amount) {
    if (amount > remaining) {
        return false;
    }
    remaining -= amount;
    return true;
}

bool consume_string_budget(size_t &remaining, const std::string &value) {
    if (value.size() > kPartitionedDesCheckpointArchiveMaxStringBytes || remaining < 2) {
        return false;
    }
    size_t escaped_size = 2;
    for (const unsigned char byte : value) {
        size_t encoded_size = 1;
        if (byte == '\\' || byte == '"' || byte == '\b' || byte == '\f' || byte == '\n' ||
            byte == '\r' || byte == '\t') {
            encoded_size = 2;
        } else if (byte < 0x20U) {
            encoded_size = 6;
        }
        if (encoded_size > remaining - escaped_size) {
            return false;
        }
        escaped_size += encoded_size;
    }
    return consume_budget(remaining, escaped_size);
}

bool consume_provenance_budget(size_t &remaining, const TraceProvenance &provenance) {
    if (provenance.notes.size() > kPartitionedDesMaxStreamRecords ||
        !consume_budget(remaining, 512) ||
        !consume_string_budget(remaining, provenance.source_id) ||
        !consume_string_budget(remaining, provenance.generation_path) ||
        !consume_string_budget(remaining, provenance.capture_or_generation_time) ||
        !consume_string_budget(remaining, provenance.upstream_tooling) ||
        !consume_string_budget(remaining, provenance.trace_kind)) {
        return false;
    }
    for (const std::string &note : provenance.notes) {
        if (!consume_string_budget(remaining, note) || !consume_budget(remaining, 1)) {
            return false;
        }
    }
    return true;
}

bool consume_event_budget(size_t &remaining, const SimulationEventIngressRecord &record) {
    if (record.event.dependency_event_ids.size() > kPartitionedDesMaxStreamRecords ||
        !consume_budget(remaining, 512) ||
        !consume_string_budget(remaining, record.event.header.schema_version) ||
        !consume_string_budget(remaining, record.event.header.contract_kind) ||
        !consume_string_budget(remaining, record.event.header.object_id) ||
        !consume_string_budget(remaining, record.event.event_id) ||
        !consume_string_budget(remaining, record.event.subject_id) ||
        !consume_string_budget(remaining, record.event.event_kind)) {
        return false;
    }
    for (const std::string &dependency : record.event.dependency_event_ids) {
        if (!consume_string_budget(remaining, dependency) || !consume_budget(remaining, 1)) {
            return false;
        }
    }
    return true;
}

bool archive_within_serialization_budget(const PartitionedDesCheckpointArchive &archive) {
    const DesCheckpoint &checkpoint = archive.checkpoint;
    if (checkpoint.pending_events.size() > kPartitionedDesMaxStreamRecords ||
        checkpoint.committed_events.size() > kPartitionedDesMaxStreamRecords ||
        checkpoint.completed_event_ids.size() > kPartitionedDesMaxStreamRecords ||
        checkpoint.subject_versions.size() > kPartitionedDesMaxStreamRecords) {
        return false;
    }
    size_t remaining = kPartitionedDesCheckpointArchiveMaxBytes;
    if (!consume_budget(remaining, 2048) ||
        !consume_string_budget(remaining, archive.schema_version) ||
        !consume_string_budget(remaining, archive.partition_configuration_digest) ||
        !consume_string_budget(remaining, archive.archive_digest) ||
        !consume_provenance_budget(remaining, archive.provenance) ||
        !consume_string_budget(remaining, checkpoint.run_id) ||
        !consume_string_budget(remaining, checkpoint.attempt_id) ||
        !consume_string_budget(remaining, checkpoint.configuration_digest)) {
        return false;
    }
    for (const SimulationEventIngressRecord &record : checkpoint.pending_events) {
        if (!consume_event_budget(remaining, record)) {
            return false;
        }
    }
    for (const std::string &event_id : checkpoint.completed_event_ids) {
        if (!consume_string_budget(remaining, event_id) || !consume_budget(remaining, 1)) {
            return false;
        }
    }
    for (const auto &entry : checkpoint.subject_versions) {
        if (!consume_budget(remaining, 64) || !consume_string_budget(remaining, entry.first)) {
            return false;
        }
    }
    for (const SimulationEventIngressRecord &record : checkpoint.committed_events) {
        if (!consume_event_budget(remaining, record)) {
            return false;
        }
    }
    return true;
}

bool partition_configuration_within_digest_budget(const PartitionedDesConfiguration &partitioning) {
    size_t remaining = kPartitionedDesCheckpointArchiveMaxBytes;
    if (!consume_budget(remaining, 1024) ||
        !consume_string_budget(remaining, partitioning.schema_version) ||
        !consume_provenance_budget(remaining, partitioning.provenance)) {
        return false;
    }
    size_t subject_count = 0;
    for (const DesPartitionSpec &partition : partitioning.partitions) {
        if (partition.subject_ids.size() > kPartitionedDesMaxStreamRecords - subject_count ||
            !consume_budget(remaining, 64) ||
            !consume_string_budget(remaining, partition.partition_id)) {
            return false;
        }
        subject_count += partition.subject_ids.size();
        for (const std::string &subject_id : partition.subject_ids) {
            if (!consume_string_budget(remaining, subject_id) || !consume_budget(remaining, 1)) {
                return false;
            }
        }
    }
    return true;
}

std::string event_json(const SimulationEventIngressRecord &record) {
    const auto &header = record.event.header;
    std::ostringstream out;
    out << "{\"boundary\":\"" << escape_json_string(to_string(record.boundary))
        << "\",\"origin\":\"" << escape_json_string(to_string(record.origin))
        << "\",\"header_schema_version\":\"" << escape_json_string(header.schema_version)
        << "\",\"contract_kind\":\"" << escape_json_string(header.contract_kind)
        << "\",\"object_id\":\"" << escape_json_string(header.object_id) << "\",\"source_mode\":\""
        << escape_json_string(to_string(header.source_mode)) << "\",\"gpu_participation_mode\":\""
        << escape_json_string(to_string(header.gpu_participation_mode)) << "\",\"fidelity_tier\":\""
        << escape_json_string(to_string(header.fidelity_tier)) << "\",\"evidence_grade\":\""
        << escape_json_string(to_string(header.evidence_grade)) << "\",\"event_id\":\""
        << escape_json_string(record.event.event_id) << "\",\"subject_id\":\""
        << escape_json_string(record.event.subject_id) << "\",\"event_kind\":\""
        << escape_json_string(record.event.event_kind)
        << "\",\"event_time_ps\":" << record.event.event_time_ps
        << ",\"dependency_event_ids\":" << string_array_json(record.event.dependency_event_ids)
        << '}';
    return out.str();
}

std::string event_array_json(const std::vector<SimulationEventIngressRecord> &events) {
    std::ostringstream out;
    out << '[';
    for (size_t index = 0; index < events.size(); ++index) {
        if (index != 0) {
            out << ',';
        }
        out << event_json(events[index]);
    }
    out << ']';
    return out.str();
}

std::string checkpoint_json(const DesCheckpoint &checkpoint) {
    std::ostringstream out;
    out << "{\"run_id\":\"" << escape_json_string(checkpoint.run_id) << "\",\"attempt_id\":\""
        << escape_json_string(checkpoint.attempt_id) << "\",\"configuration_digest\":\""
        << escape_json_string(checkpoint.configuration_digest)
        << "\",\"logical_time_ps\":" << checkpoint.logical_time_ps
        << ",\"pending_events\":" << event_array_json(checkpoint.pending_events)
        << ",\"completed_event_ids\":" << string_array_json(checkpoint.completed_event_ids)
        << ",\"subject_versions\":[";
    bool first = true;
    for (const auto &entry : checkpoint.subject_versions) {
        if (!first) {
            out << ',';
        }
        first = false;
        out << "{\"subject_id\":\"" << escape_json_string(entry.first)
            << "\",\"version\":" << entry.second << '}';
    }
    out << "],\"committed_events\":" << event_array_json(checkpoint.committed_events) << '}';
    return out.str();
}

std::string archive_payload_json(const PartitionedDesCheckpointArchive &archive) {
    std::ostringstream out;
    out << "{\"schema_version\":\"" << escape_json_string(archive.schema_version)
        << "\",\"partition_configuration_digest\":\""
        << escape_json_string(archive.partition_configuration_digest)
        << "\",\"provenance\":" << Core::to_json(archive.provenance)
        << ",\"checkpoint\":" << checkpoint_json(archive.checkpoint) << '}';
    return out.str();
}

const JsonValue &required(const JsonObject &object, const std::string &key) {
    const auto value = object.find(key);
    if (value == object.end()) {
        throw std::runtime_error("missing required field: " + key);
    }
    return value->second;
}

void require_keys(const JsonObject &object, const std::set<std::string> &keys,
                  const std::string &field) {
    if (object.size() != keys.size()) {
        throw std::runtime_error("unexpected fields in " + field);
    }
    for (const std::string &key : keys) {
        (void)required(object, key);
    }
}

std::string required_string(const JsonObject &object, const std::string &key) {
    const JsonValue &value = required(object, key);
    if (!value.is_string() ||
        value.as_string().size() > kPartitionedDesCheckpointArchiveMaxStringBytes) {
        throw std::runtime_error("field must be a bounded string: " + key);
    }
    return value.as_string();
}

uint64_t required_uint64(const JsonObject &object, const std::string &key) {
    const JsonValue &value = required(object, key);
    if (!value.is_number()) {
        throw std::runtime_error("field must be an integer: " + key);
    }
    const std::string &token = value.as_number_token();
    uint64_t parsed = 0;
    const auto converted = std::from_chars(token.data(), token.data() + token.size(), parsed);
    if (converted.ec != std::errc{} || converted.ptr != token.data() + token.size()) {
        throw std::runtime_error("field must be an unsigned 64-bit integer: " + key);
    }
    return parsed;
}

std::vector<std::string> required_string_array(const JsonObject &object, const std::string &key,
                                               const size_t maximum_size) {
    const JsonValue &value = required(object, key);
    if (!value.is_array() || value.as_array().size() > maximum_size) {
        throw std::runtime_error("field must be a bounded string array: " + key);
    }
    std::vector<std::string> result;
    result.reserve(value.as_array().size());
    for (const JsonValue &entry : value.as_array()) {
        if (!entry.is_string()) {
            throw std::runtime_error("array entry must be a string: " + key);
        }
        if (entry.as_string().size() > kPartitionedDesCheckpointArchiveMaxStringBytes) {
            throw std::runtime_error("array string exceeds archive bounds: " + key);
        }
        result.push_back(entry.as_string());
    }
    return result;
}

TraceSourceMode parse_source_mode(const std::string &value) {
    if (value == "real_trace") {
        return TraceSourceMode::RealTrace;
    }
    if (value == "synthetic_trace") {
        return TraceSourceMode::SyntheticTrace;
    }
    if (value == "compatibility_harness_trace") {
        return TraceSourceMode::CompatibilityHarnessTrace;
    }
    throw std::runtime_error("unsupported source_mode");
}

CalibrationLevel parse_calibration_level(const std::string &value) {
    if (value == "uncalibrated") {
        return CalibrationLevel::Uncalibrated;
    }
    if (value == "partially_calibrated") {
        return CalibrationLevel::PartiallyCalibrated;
    }
    if (value == "calibrated") {
        return CalibrationLevel::Calibrated;
    }
    if (value == "held_out_validated") {
        return CalibrationLevel::HeldOutValidated;
    }
    throw std::runtime_error("unsupported calibration_level");
}

AllowedClaimScope parse_claim_scope(const std::string &value) {
    if (value == "exploratory") {
        return AllowedClaimScope::Exploratory;
    }
    if (value == "comparative") {
        return AllowedClaimScope::Comparative;
    }
    if (value == "calibrated_prediction") {
        return AllowedClaimScope::CalibratedPrediction;
    }
    if (value == "held_out_validation") {
        return AllowedClaimScope::HeldOutValidation;
    }
    throw std::runtime_error("unsupported allowed_claim_scope");
}

StableSimulationBoundary parse_boundary(const std::string &value) {
    if (value == "unspecified") {
        return StableSimulationBoundary::Unspecified;
    }
    if (value == "request") {
        return StableSimulationBoundary::Request;
    }
    if (value == "inference_engine_state") {
        return StableSimulationBoundary::InferenceEngineState;
    }
    if (value == "model_execution_call") {
        return StableSimulationBoundary::ModelExecutionCall;
    }
    if (value == "execution_fragment") {
        return StableSimulationBoundary::ExecutionFragment;
    }
    if (value == "resource_operation") {
        return StableSimulationBoundary::ResourceOperation;
    }
    if (value == "communication_demand") {
        return StableSimulationBoundary::CommunicationDemand;
    }
    throw std::runtime_error("unsupported boundary");
}

SimulationEventOrigin parse_origin(const std::string &value) {
    if (value == "inference_runtime") {
        return SimulationEventOrigin::InferenceRuntime;
    }
    if (value == "execution_semantics") {
        return SimulationEventOrigin::ExecutionSemantics;
    }
    if (value == "kv_cache_model") {
        return SimulationEventOrigin::KvCacheModel;
    }
    if (value == "device_performance_model") {
        return SimulationEventOrigin::DevicePerformanceModel;
    }
    if (value == "collective_semantics") {
        return SimulationEventOrigin::CollectiveSemantics;
    }
    if (value == "network_hardware_resources") {
        return SimulationEventOrigin::NetworkHardwareResources;
    }
    throw std::runtime_error("unsupported origin");
}

GpuParticipationMode parse_gpu_mode(const std::string &value) {
    if (value == "gpu_free") {
        return GpuParticipationMode::GpuFree;
    }
    if (value == "gpu_assisted_trace") {
        return GpuParticipationMode::GpuAssistedTrace;
    }
    if (value == "gpu_in_loop") {
        return GpuParticipationMode::GpuInLoop;
    }
    throw std::runtime_error("unsupported gpu_participation_mode");
}

FidelityTier parse_fidelity(const std::string &value) {
    if (value == "analytical") {
        return FidelityTier::Analytical;
    }
    if (value == "des") {
        return FidelityTier::DES;
    }
    if (value == "cycle") {
        return FidelityTier::Cycle;
    }
    throw std::runtime_error("unsupported fidelity_tier");
}

EvidenceGrade parse_evidence_grade(const std::string &value) {
    if (value == "synthetic_consistency") {
        return EvidenceGrade::SyntheticConsistency;
    }
    if (value == "compatibility_cross_check") {
        return EvidenceGrade::CompatibilityCrossCheck;
    }
    if (value == "real_calibration") {
        return EvidenceGrade::RealCalibration;
    }
    if (value == "held_out_real_validation") {
        return EvidenceGrade::HeldOutRealValidation;
    }
    throw std::runtime_error("unsupported evidence_grade");
}

TraceProvenance parse_provenance(const JsonValue &value) {
    if (!value.is_object()) {
        throw std::runtime_error("provenance must be an object");
    }
    const JsonObject &object = value.as_object();
    require_keys(object,
                 {"allowed_claim_scope", "calibration_level", "capture_or_generation_time",
                  "generation_path", "notes", "source_id", "source_mode", "trace_kind",
                  "upstream_tooling"},
                 "provenance");
    TraceProvenance provenance;
    provenance.source_mode = parse_source_mode(required_string(object, "source_mode"));
    provenance.calibration_level =
        parse_calibration_level(required_string(object, "calibration_level"));
    provenance.allowed_claim_scope =
        parse_claim_scope(required_string(object, "allowed_claim_scope"));
    provenance.source_id = required_string(object, "source_id");
    provenance.generation_path = required_string(object, "generation_path");
    provenance.capture_or_generation_time = required_string(object, "capture_or_generation_time");
    provenance.upstream_tooling = required_string(object, "upstream_tooling");
    provenance.trace_kind = required_string(object, "trace_kind");
    provenance.notes = required_string_array(object, "notes", kPartitionedDesMaxStreamRecords);
    return provenance;
}

SimulationEventIngressRecord parse_event(const JsonValue &value) {
    if (!value.is_object()) {
        throw std::runtime_error("checkpoint event must be an object");
    }
    const JsonObject &object = value.as_object();
    require_keys(object,
                 {"boundary", "contract_kind", "dependency_event_ids", "event_id", "event_kind",
                  "event_time_ps", "evidence_grade", "fidelity_tier", "gpu_participation_mode",
                  "header_schema_version", "object_id", "origin", "source_mode", "subject_id"},
                 "checkpoint event");
    SimulationEventIngressRecord record;
    record.boundary = parse_boundary(required_string(object, "boundary"));
    record.origin = parse_origin(required_string(object, "origin"));
    record.event.header.schema_version = required_string(object, "header_schema_version");
    record.event.header.contract_kind = required_string(object, "contract_kind");
    record.event.header.object_id = required_string(object, "object_id");
    record.event.header.source_mode = parse_source_mode(required_string(object, "source_mode"));
    record.event.header.gpu_participation_mode =
        parse_gpu_mode(required_string(object, "gpu_participation_mode"));
    record.event.header.fidelity_tier = parse_fidelity(required_string(object, "fidelity_tier"));
    record.event.header.evidence_grade =
        parse_evidence_grade(required_string(object, "evidence_grade"));
    record.event.event_id = required_string(object, "event_id");
    record.event.subject_id = required_string(object, "subject_id");
    record.event.event_kind = required_string(object, "event_kind");
    record.event.event_time_ps = required_uint64(object, "event_time_ps");
    record.event.dependency_event_ids =
        required_string_array(object, "dependency_event_ids", kPartitionedDesMaxStreamRecords);
    return record;
}

std::vector<SimulationEventIngressRecord> parse_events(const JsonObject &object,
                                                       const std::string &key) {
    const JsonValue &value = required(object, key);
    if (!value.is_array() || value.as_array().size() > kPartitionedDesMaxStreamRecords) {
        throw std::runtime_error("checkpoint event array exceeds archive bounds");
    }
    std::vector<SimulationEventIngressRecord> events;
    events.reserve(value.as_array().size());
    for (const JsonValue &entry : value.as_array()) {
        events.push_back(parse_event(entry));
    }
    return events;
}

DesCheckpoint parse_checkpoint(const JsonValue &value) {
    if (!value.is_object()) {
        throw std::runtime_error("checkpoint must be an object");
    }
    const JsonObject &object = value.as_object();
    require_keys(object,
                 {"attempt_id", "committed_events", "completed_event_ids", "configuration_digest",
                  "logical_time_ps", "pending_events", "run_id", "subject_versions"},
                 "checkpoint");
    DesCheckpoint checkpoint;
    checkpoint.run_id = required_string(object, "run_id");
    checkpoint.attempt_id = required_string(object, "attempt_id");
    checkpoint.configuration_digest = required_string(object, "configuration_digest");
    checkpoint.logical_time_ps = required_uint64(object, "logical_time_ps");
    checkpoint.pending_events = parse_events(object, "pending_events");
    checkpoint.completed_event_ids =
        required_string_array(object, "completed_event_ids", kPartitionedDesMaxStreamRecords);
    checkpoint.committed_events = parse_events(object, "committed_events");

    const std::string versions_key = "subject_versions";
    const JsonValue &versions = required(object, versions_key);
    if (!versions.is_array() || versions.as_array().size() > kPartitionedDesMaxStreamRecords) {
        throw std::runtime_error("subject_versions must be a bounded array");
    }
    for (const JsonValue &entry : versions.as_array()) {
        if (!entry.is_object()) {
            throw std::runtime_error("subject version entry must be an object");
        }
        const JsonObject &version = entry.as_object();
        require_keys(version, {"subject_id", "version"}, "subject version");
        const std::string subject_id = required_string(version, "subject_id");
        if (subject_id.empty() ||
            !checkpoint.subject_versions.emplace(subject_id, required_uint64(version, "version"))
                 .second) {
            throw std::runtime_error("subject version identities must be nonempty and unique");
        }
    }
    return checkpoint;
}

ContractResult validate_archive_intrinsics(const PartitionedDesCheckpointArchive &archive) {
    if (!archive_within_serialization_budget(archive)) {
        return archive_failure("PARTITIONED_DES_ARCHIVE_SIZE_EXCEEDED",
                               "checkpoint archive exceeds serialization budgets");
    }
    if (archive.schema_version != kPartitionedDesCheckpointArchiveSchemaVersion ||
        archive.archive_digest != digest_text(archive_payload_json(archive))) {
        return archive_failure("PARTITIONED_DES_ARCHIVE_DIGEST_MISMATCH",
                               "checkpoint archive schema and content digest must verify");
    }
    const DesCheckpoint &checkpoint = archive.checkpoint;
    if ((checkpoint.committed_events.empty() && checkpoint.pending_events.empty()) ||
        checkpoint.committed_events.size() != checkpoint.completed_event_ids.size() ||
        checkpoint.committed_events.size() > kPartitionedDesMaxStreamRecords ||
        checkpoint.pending_events.size() > kPartitionedDesMaxStreamRecords) {
        return archive_failure("PARTITIONED_DES_ARCHIVE_CHECKPOINT_INVALID",
                               "checkpoint event collections must be nonempty, coherent, and "
                               "bounded");
    }

    std::set<std::string> known_ids;
    std::map<std::string, size_t> committed_indices;
    std::map<std::string, uint64_t> expected_versions;
    uint64_t committed_time = 0;
    bool has_committed_event = false;
    for (size_t index = 0; index < checkpoint.committed_events.size(); ++index) {
        const SimulationEventIngressRecord &record = checkpoint.committed_events[index];
        if (record.event.event_id != checkpoint.completed_event_ids[index] ||
            record.event.header.schema_version != kPlatformContractSchemaVersion ||
            record.event.header.contract_kind != "simulation_event" ||
            record.event.header.object_id != record.event.event_id ||
            record.event.header.source_mode != archive.provenance.source_mode ||
            !compatible_event_evidence_grade(archive.provenance,
                                             record.event.header.evidence_grade) ||
            record.event.event_id.empty() || record.event.subject_id.empty() ||
            record.event.event_kind.empty() ||
            (has_committed_event && record.event.event_time_ps < committed_time) ||
            record.event.event_time_ps > checkpoint.logical_time_ps ||
            !known_ids.insert(record.event.event_id).second ||
            !committed_indices.emplace(record.event.event_id, index).second) {
            return archive_failure("PARTITIONED_DES_ARCHIVE_CHECKPOINT_INVALID",
                                   "committed checkpoint events failed intrinsic validation",
                                   record.event.event_id);
        }
        committed_time = record.event.event_time_ps;
        has_committed_event = true;
        ++expected_versions[record.event.subject_id];
    }
    std::vector<size_t> dependency_counts(checkpoint.committed_events.size(), 0);
    std::vector<std::vector<size_t>> dependents(checkpoint.committed_events.size());
    for (size_t index = 0; index < checkpoint.committed_events.size(); ++index) {
        for (const std::string &dependency_id :
             checkpoint.committed_events[index].event.dependency_event_ids) {
            const auto dependency = committed_indices.find(dependency_id);
            if (dependency == committed_indices.end()) {
                return archive_failure("PARTITIONED_DES_ARCHIVE_CHECKPOINT_INVALID",
                                       "committed checkpoint dependencies must resolve",
                                       checkpoint.committed_events[index].event.event_id);
            }
            ++dependency_counts[index];
            dependents[dependency->second].push_back(index);
        }
    }
    const auto ready_less = [&](const size_t lhs, const size_t rhs) {
        return deterministic_des_event_less(checkpoint.committed_events[lhs],
                                            checkpoint.committed_events[rhs]);
    };
    std::set<size_t, decltype(ready_less)> ready(ready_less);
    for (size_t index = 0; index < dependency_counts.size(); ++index) {
        if (dependency_counts[index] == 0) {
            ready.insert(index);
        }
    }
    for (size_t expected_index = 0; expected_index < checkpoint.committed_events.size();
         ++expected_index) {
        if (ready.empty() || *ready.begin() != expected_index) {
            return archive_failure(
                "PARTITIONED_DES_ARCHIVE_CHECKPOINT_INVALID",
                "committed checkpoint events must preserve deterministic ready-event order",
                checkpoint.committed_events[expected_index].event.event_id);
        }
        const size_t committed_index = *ready.begin();
        ready.erase(ready.begin());
        for (const size_t dependent : dependents[committed_index]) {
            if (--dependency_counts[dependent] == 0) {
                ready.insert(dependent);
            }
        }
    }
    if ((has_committed_event && committed_time != checkpoint.logical_time_ps) ||
        expected_versions != checkpoint.subject_versions) {
        return archive_failure("PARTITIONED_DES_ARCHIVE_CHECKPOINT_INVALID",
                               "logical time and subject versions must match committed events");
    }
    for (const SimulationEventIngressRecord &record : checkpoint.pending_events) {
        if (record.event.header.schema_version != kPlatformContractSchemaVersion ||
            record.event.header.contract_kind != "simulation_event" ||
            record.event.header.object_id != record.event.event_id ||
            record.event.header.source_mode != archive.provenance.source_mode ||
            !compatible_event_evidence_grade(archive.provenance,
                                             record.event.header.evidence_grade) ||
            record.event.event_id.empty() || record.event.subject_id.empty() ||
            record.event.event_kind.empty() ||
            record.event.event_time_ps < checkpoint.logical_time_ps ||
            !known_ids.insert(record.event.event_id).second) {
            return archive_failure("PARTITIONED_DES_ARCHIVE_CHECKPOINT_INVALID",
                                   "pending checkpoint events failed intrinsic validation",
                                   record.event.event_id);
        }
    }
    for (const SimulationEventIngressRecord &record : checkpoint.pending_events) {
        const bool dependencies_known = std::all_of(
            record.event.dependency_event_ids.begin(), record.event.dependency_event_ids.end(),
            [&](const std::string &id) { return known_ids.count(id) != 0; });
        if (!dependencies_known) {
            return archive_failure("PARTITIONED_DES_ARCHIVE_CHECKPOINT_INVALID",
                                   "pending checkpoint dependencies must remain in the archive",
                                   record.event.event_id);
        }
    }
    return contract_success();
}

} // namespace

bool PartitionedDesCheckpointArchiveResult::succeeded() const noexcept {
    return result.succeeded();
}

ContractResult validate_partitioned_des_checkpoint_archive(
    const DesRunConfiguration &configuration, const PartitionedDesCheckpointArchive &archive,
    const PartitionedDesConfiguration &partitioning) noexcept {
    try {
        ContractResult intrinsic_validation = validate_archive_intrinsics(archive);
        if (!intrinsic_validation.succeeded()) {
            return intrinsic_validation;
        }
        if (partitioning.schema_version != kPartitionedDesSchemaVersion ||
            partitioning.synchronization_window_ps == 0 || partitioning.max_stream_records == 0 ||
            partitioning.max_stream_records > kPartitionedDesMaxStreamRecords ||
            partitioning.partitions.size() < 2 ||
            partitioning.partitions.size() > kPartitionedDesMaxPartitions ||
            !compatible_provenance(partitioning.provenance) ||
            !partition_configuration_within_digest_budget(partitioning)) {
            return archive_failure("PARTITIONED_DES_ARCHIVE_CONFIGURATION_MISMATCH",
                                   "archive partition configuration must be supported");
        }
        if (archive.partition_configuration_digest !=
                partitioned_des_configuration_digest(partitioning) ||
            !same_provenance(archive.provenance, partitioning.provenance)) {
            return archive_failure("PARTITIONED_DES_ARCHIVE_CONFIGURATION_MISMATCH",
                                   "checkpoint archive must match partitioning and provenance");
        }
        const DesCheckpoint &checkpoint = archive.checkpoint;
        if (checkpoint.run_id != configuration.run_id ||
            checkpoint.attempt_id != configuration.attempt_id ||
            checkpoint.configuration_digest != configuration.configuration_digest ||
            checkpoint.logical_time_ps < configuration.start_time_ps ||
            checkpoint.logical_time_ps > configuration.stop_time_ps ||
            checkpoint.committed_events.size() > configuration.max_committed_events ||
            (!checkpoint.committed_events.empty() &&
             checkpoint.committed_events.front().event.event_time_ps <
                 configuration.start_time_ps) ||
            (checkpoint.committed_events.empty() &&
             checkpoint.logical_time_ps != configuration.start_time_ps)) {
            return archive_failure("PARTITIONED_DES_ARCHIVE_CHECKPOINT_INVALID",
                                   "checkpoint identity, time, and event bounds must be coherent");
        }

        std::map<std::string, size_t> ownership;
        std::set<std::string> partition_ids;
        for (size_t partition_index = 0; partition_index < partitioning.partitions.size();
             ++partition_index) {
            const DesPartitionSpec &partition = partitioning.partitions[partition_index];
            if (partition.partition_id.empty() || partition.subject_ids.empty() ||
                !partition_ids.insert(partition.partition_id).second) {
                return archive_failure("PARTITIONED_DES_ARCHIVE_CHECKPOINT_INVALID",
                                       "partition identities and ownership must be unique");
            }
            for (const std::string &subject_id : partition.subject_ids) {
                if (subject_id.empty() || !ownership.emplace(subject_id, partition_index).second) {
                    return archive_failure("PARTITIONED_DES_ARCHIVE_CHECKPOINT_INVALID",
                                           "checkpoint subject ownership must be unique");
                }
            }
        }

        for (const SimulationEventIngressRecord &record : checkpoint.committed_events) {
            if (ownership.count(record.event.subject_id) == 0) {
                return archive_failure("PARTITIONED_DES_ARCHIVE_CHECKPOINT_INVALID",
                                       "committed event subject must have an owner",
                                       record.event.subject_id);
            }
            const bool bounded =
                configuration.start_boundary != StableSimulationBoundary::Unspecified ||
                configuration.stop_boundary != StableSimulationBoundary::Unspecified;
            const int boundary = static_cast<int>(record.boundary);
            if ((bounded && record.boundary == StableSimulationBoundary::Unspecified) ||
                (configuration.start_boundary != StableSimulationBoundary::Unspecified &&
                 boundary < static_cast<int>(configuration.start_boundary)) ||
                (configuration.stop_boundary != StableSimulationBoundary::Unspecified &&
                 boundary > static_cast<int>(configuration.stop_boundary))) {
                return archive_failure("PARTITIONED_DES_ARCHIVE_CHECKPOINT_INVALID",
                                       "committed event must remain within the configured "
                                       "semantic boundary range",
                                       record.event.event_id);
            }
        }
        for (const SimulationEventIngressRecord &record : checkpoint.pending_events) {
            if (ownership.count(record.event.subject_id) == 0) {
                return archive_failure("PARTITIONED_DES_ARCHIVE_CHECKPOINT_INVALID",
                                       "pending event subject must have an owner",
                                       record.event.subject_id);
            }
        }
        return contract_success();
    } catch (const std::exception &) {
        return archive_failure("PARTITIONED_DES_ARCHIVE_CHECKPOINT_INVALID",
                               "checkpoint archive semantic validation raised an exception");
    }
}

std::string partitioned_des_configuration_digest(const PartitionedDesConfiguration &partitioning) {
    uint64_t hash = 1469598103934665603ULL;
    const auto append = [&](const std::string &value) {
        hash = fnv1a(std::to_string(value.size()), hash);
        hash = fnv1a(":", hash);
        hash = fnv1a(value, hash);
    };
    append(partitioning.schema_version);
    append(std::to_string(partitioning.synchronization_window_ps));
    append(std::to_string(partitioning.max_stream_records));
    append(to_string(partitioning.fallback_policy));
    append(to_string(partitioning.provenance.source_mode));
    append(to_string(partitioning.provenance.calibration_level));
    append(to_string(partitioning.provenance.allowed_claim_scope));
    append(partitioning.provenance.source_id);
    append(partitioning.provenance.generation_path);
    append(partitioning.provenance.capture_or_generation_time);
    append(partitioning.provenance.upstream_tooling);
    append(partitioning.provenance.trace_kind);
    append(std::to_string(partitioning.provenance.notes.size()));
    for (const std::string &note : partitioning.provenance.notes) {
        append(note);
    }
    append(std::to_string(partitioning.partitions.size()));
    for (const DesPartitionSpec &partition : partitioning.partitions) {
        append(partition.partition_id);
        append(std::to_string(partition.subject_ids.size()));
        for (const std::string &subject_id : partition.subject_ids) {
            append(subject_id);
        }
    }
    return digest_hash(hash);
}

PartitionedDesCheckpointArchiveResult
make_partitioned_des_checkpoint_archive(const DesRunConfiguration &configuration,
                                        const DesCheckpoint &checkpoint,
                                        const PartitionedDesConfiguration &partitioning) noexcept {
    try {
        if (checkpoint.run_id != configuration.run_id ||
            checkpoint.attempt_id != configuration.attempt_id ||
            checkpoint.configuration_digest != configuration.configuration_digest) {
            return failed_archive("PARTITIONED_DES_ARCHIVE_CHECKPOINT_MISMATCH",
                                  "archive checkpoint identity must match the frozen run");
        }
        if (!partition_configuration_within_digest_budget(partitioning)) {
            return failed_archive("PARTITIONED_DES_ARCHIVE_SIZE_EXCEEDED",
                                  "partition configuration exceeds digest budgets");
        }
        PartitionedDesCheckpointArchiveResult result;
        result.archive.provenance = partitioning.provenance;
        result.archive.checkpoint = checkpoint;
        if (!archive_within_serialization_budget(result.archive)) {
            return failed_archive("PARTITIONED_DES_ARCHIVE_SIZE_EXCEEDED",
                                  "checkpoint archive exceeds pre-serialization budgets");
        }
        result.archive.partition_configuration_digest =
            partitioned_des_configuration_digest(partitioning);
        if (!archive_within_serialization_budget(result.archive)) {
            return failed_archive("PARTITIONED_DES_ARCHIVE_SIZE_EXCEEDED",
                                  "checkpoint archive exceeds pre-serialization budgets");
        }
        result.archive.archive_digest = digest_text(archive_payload_json(result.archive));
        ContractResult validation = validate_partitioned_des_checkpoint_archive(
            configuration, result.archive, partitioning);
        if (!validation.succeeded()) {
            result.result = validation;
            return result;
        }
        const std::string json = to_json(result.archive);
        if (json.size() > kPartitionedDesCheckpointArchiveMaxBytes) {
            return failed_archive("PARTITIONED_DES_ARCHIVE_SIZE_EXCEEDED",
                                  "checkpoint archive exceeds the bounded persistent size");
        }
        PartitionedDesCheckpointArchiveResult reparsed =
            parse_partitioned_des_checkpoint_archive(json);
        if (!reparsed.succeeded()) {
            result.result = reparsed.result;
            return result;
        }
        result.result = contract_success();
        return result;
    } catch (const std::exception &) {
        return failed_archive("PARTITIONED_DES_ARCHIVE_CREATION_FAILED",
                              "checkpoint archive could not be created");
    }
}

std::string to_json(const PartitionedDesCheckpointArchive &archive) {
    if (!archive_within_serialization_budget(archive)) {
        throw std::length_error("checkpoint archive exceeds serialization budgets");
    }
    const std::string payload = archive_payload_json(archive);
    return payload.substr(0, payload.size() - 1) + ",\"archive_digest\":\"" +
           escape_json_string(archive.archive_digest) + "\"}";
}

PartitionedDesCheckpointArchiveResult
parse_partitioned_des_checkpoint_archive(const std::string &json) noexcept {
    if (json.empty() || json.size() > kPartitionedDesCheckpointArchiveMaxBytes) {
        return failed_archive("PARTITIONED_DES_ARCHIVE_SIZE_INVALID",
                              "checkpoint archive must be nonempty and within the size bound");
    }
    try {
        const JsonValue root = JsonParser(json).parse();
        if (!root.is_object()) {
            throw std::runtime_error("archive root must be an object");
        }
        const JsonObject &object = root.as_object();
        require_keys(object,
                     {"archive_digest", "checkpoint", "partition_configuration_digest",
                      "provenance", "schema_version"},
                     "archive root");
        PartitionedDesCheckpointArchiveResult result;
        result.archive.schema_version = required_string(object, "schema_version");
        if (result.archive.schema_version != kPartitionedDesCheckpointArchiveSchemaVersion) {
            return failed_archive("PARTITIONED_DES_ARCHIVE_SCHEMA_UNSUPPORTED",
                                  "checkpoint archive schema is unsupported", "schema_version");
        }
        result.archive.partition_configuration_digest =
            required_string(object, "partition_configuration_digest");
        result.archive.archive_digest = required_string(object, "archive_digest");
        result.archive.provenance = parse_provenance(required(object, "provenance"));
        result.archive.checkpoint = parse_checkpoint(required(object, "checkpoint"));
        if (result.archive.partition_configuration_digest.empty()) {
            return failed_archive("PARTITIONED_DES_ARCHIVE_DIGEST_MISMATCH",
                                  "checkpoint archive content digest did not verify");
        }
        ContractResult intrinsic_validation = validate_archive_intrinsics(result.archive);
        if (!intrinsic_validation.succeeded()) {
            result.result = intrinsic_validation;
            return result;
        }
        result.result = contract_success();
        return result;
    } catch (const std::exception &) {
        return failed_archive("PARTITIONED_DES_ARCHIVE_PARSE_FAILED",
                              "checkpoint archive failed strict JSON parsing");
    }
}

ContractResult
write_partitioned_des_checkpoint_archive(const std::string &path,
                                         const PartitionedDesCheckpointArchive &archive) noexcept {
    try {
        const std::string json = to_json(archive);
        const auto verified = parse_partitioned_des_checkpoint_archive(json);
        if (path.empty() || !verified.succeeded()) {
            return archive_failure("PARTITIONED_DES_ARCHIVE_WRITE_INVALID",
                                   "only a verified archive can be persisted", path);
        }
        std::error_code existence_error;
        if (std::filesystem::exists(path, existence_error) || existence_error) {
            return archive_failure("PARTITIONED_DES_ARCHIVE_TARGET_EXISTS",
                                   "checkpoint persistence must not replace an existing archive",
                                   path);
        }
        const std::string temporary_path = path + "." + archive.archive_digest + ".tmp";
        if (std::filesystem::exists(temporary_path, existence_error) || existence_error) {
            return archive_failure("PARTITIONED_DES_ARCHIVE_STAGING_EXISTS",
                                   "checkpoint staging path must be unused", temporary_path);
        }
        if (!write_text_file(temporary_path, json)) {
            std::error_code cleanup_error;
            (void)std::filesystem::remove(temporary_path, cleanup_error);
            return archive_failure("PARTITIONED_DES_ARCHIVE_WRITE_FAILED",
                                   "checkpoint archive could not be persisted", path);
        }
        const auto staged = read_partitioned_des_checkpoint_archive(temporary_path);
        std::error_code cleanup_error;
        if (!staged.succeeded() || staged.archive.archive_digest != archive.archive_digest) {
            (void)std::filesystem::remove(temporary_path, cleanup_error);
            return archive_failure("PARTITIONED_DES_ARCHIVE_WRITE_VERIFY_FAILED",
                                   "staged checkpoint archive did not verify", path);
        }
        std::error_code publish_error;
        std::filesystem::create_hard_link(temporary_path, path, publish_error);
        if (publish_error) {
            (void)std::filesystem::remove(temporary_path, cleanup_error);
            if (publish_error == std::errc::file_exists) {
                return archive_failure(
                    "PARTITIONED_DES_ARCHIVE_TARGET_EXISTS",
                    "checkpoint persistence must not replace an existing archive", path);
            }
            return archive_failure("PARTITIONED_DES_ARCHIVE_WRITE_FAILED",
                                   "verified checkpoint archive could not be published atomically",
                                   path);
        }
        (void)std::filesystem::remove(temporary_path, cleanup_error);
        const auto reloaded = read_partitioned_des_checkpoint_archive(path);
        if (!reloaded.succeeded() || reloaded.archive.archive_digest != archive.archive_digest) {
            return archive_failure("PARTITIONED_DES_ARCHIVE_WRITE_VERIFY_FAILED",
                                   "published checkpoint archive did not verify", path);
        }
        return contract_success();
    } catch (const std::exception &) {
        return archive_failure("PARTITIONED_DES_ARCHIVE_WRITE_FAILED",
                               "checkpoint archive persistence raised an exception", path);
    }
}

PartitionedDesCheckpointArchiveResult
read_partitioned_des_checkpoint_archive(const std::string &path) noexcept {
    try {
        if (path.empty()) {
            return failed_archive("PARTITIONED_DES_ARCHIVE_READ_INVALID",
                                  "checkpoint archive path must be nonempty");
        }
        std::error_code error;
        const uintmax_t size = std::filesystem::file_size(path, error);
        if (error || size == 0 || size > kPartitionedDesCheckpointArchiveMaxBytes) {
            return failed_archive("PARTITIONED_DES_ARCHIVE_READ_FAILED",
                                  "checkpoint archive file is missing or outside size bounds",
                                  path);
        }
        return parse_partitioned_des_checkpoint_archive(read_text_file_or_throw(path));
    } catch (const std::exception &) {
        return failed_archive("PARTITIONED_DES_ARCHIVE_READ_FAILED",
                              "checkpoint archive could not be read", path);
    }
}

} // namespace Core
} // namespace TileSim
