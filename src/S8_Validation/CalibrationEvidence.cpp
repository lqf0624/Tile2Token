#include "S8_Validation/CalibrationEvidence.h"

#include "Core/JsonValue.h"
#include "Core/LayerAdapters.h"
#include "Core/TextSupport.h"
#include "Core/WindTunnel.h"
#include "S1_Runtime/EngineSemanticProfile.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <iomanip>
#include <sstream>
#include <utility>

namespace TileSim {
namespace S8 {
namespace {

using Core::ContractError;
using Core::ContractResult;
using Core::ErrorCategory;

void add_error(std::vector<ContractError> &errors, const std::string &code,
               const std::string &message, const std::string &path) {
    errors.push_back({ErrorCategory::ContractViolation, code, message, path, false});
}

bool nonempty(const std::string &value) {
    return !value.empty();
}

bool is_sha256(const std::string &value) {
    if (value.size() != 64U)
        return false;
    return std::all_of(value.begin(), value.end(), [](const char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

bool finite_nonnegative(const double value) {
    return std::isfinite(value) && value >= 0.0;
}

bool calibration_level_compatible(const Core::TraceSourceMode source,
                                  const Core::CalibrationLevel level,
                                  const std::string &claim_scope) {
    if (level == Core::CalibrationLevel::Unknown)
        return false;
    if (source == Core::TraceSourceMode::SyntheticTrace)
        return level == Core::CalibrationLevel::Uncalibrated;
    if (source == Core::TraceSourceMode::CompatibilityHarnessTrace)
        return level == Core::CalibrationLevel::Uncalibrated ||
               level == Core::CalibrationLevel::PartiallyCalibrated;
    if (source == Core::TraceSourceMode::RealTrace &&
        (claim_scope == kClaimCalibratedPrediction || claim_scope == kClaimHeldOutValidation))
        return level == Core::CalibrationLevel::Calibrated ||
               (claim_scope == kClaimHeldOutValidation &&
                level == Core::CalibrationLevel::HeldOutValidated);
    return true;
}

std::string expected_artifact_schema(const std::string &kind) {
    if (kind == "metrics" || kind == "metrics_report")
        return "tilesim.metrics_report.v1";
    if (kind == "tail_cause_chain_report")
        return "tilesim.tail_cause_chain_report.v1";
    if (kind == "execution_envelope")
        return "tilesim.s7_execution_envelope.v1";
    if (kind == "validation_report")
        return "tilesim.validation_report.v1";
    return {};
}

bool parse_decimal(const std::string &value, const std::size_t offset, const std::size_t count,
                   int &output) {
    if (offset + count > value.size() || count == 0U)
        return false;
    output = 0;
    for (std::size_t index = offset; index < offset + count; ++index) {
        const char digit = value[index];
        if (digit < '0' || digit > '9')
            return false;
        output = output * 10 + (digit - '0');
    }
    return true;
}

int64_t days_from_civil(int year, unsigned month, const unsigned day) {
    year -= month <= 2U;
    const int era = (year >= 0 ? year : year - 399) / 400;
    const unsigned year_of_era = static_cast<unsigned>(year - era * 400);
    const unsigned adjusted_month = month > 2U ? month - 3U : month + 9U;
    const unsigned day_of_year = (153U * adjusted_month + 2U) / 5U + day - 1U;
    const unsigned day_of_era =
        year_of_era * 365U + year_of_era / 4U - year_of_era / 100U + day_of_year;
    return static_cast<int64_t>(era) * 146097 + static_cast<int64_t>(day_of_era) - 719468;
}

struct ParsedTimestamp {
    int64_t seconds = 0;
    int fractional_nanoseconds = 0;
};

bool parse_timestamp(const std::string &value, ParsedTimestamp &timestamp) {
    if (value.size() < 20U || value[4] != '-' || value[7] != '-' || value[10] != 'T' ||
        value[13] != ':' || value[16] != ':')
        return false;
    int year = 0;
    int month = 0;
    int day = 0;
    int hour = 0;
    int minute = 0;
    int second = 0;
    if (!parse_decimal(value, 0, 4, year) || !parse_decimal(value, 5, 2, month) ||
        !parse_decimal(value, 8, 2, day) || !parse_decimal(value, 11, 2, hour) ||
        !parse_decimal(value, 14, 2, minute) || !parse_decimal(value, 17, 2, second) || month < 1 ||
        month > 12 || day < 1 || day > 31 || hour > 23 || minute > 59 || second > 59)
        return false;
    const int days_in_month[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    int max_day = days_in_month[month - 1];
    if (month == 2 && (year % 400 == 0 || (year % 4 == 0 && year % 100 != 0)))
        max_day = 29;
    if (day > max_day)
        return false;
    std::size_t cursor = 19U;
    int fractional_nanoseconds = 0;
    if (cursor < value.size() && value[cursor] == '.') {
        ++cursor;
        const std::size_t fraction_start = cursor;
        while (cursor < value.size() && value[cursor] >= '0' && value[cursor] <= '9')
            ++cursor;
        const std::size_t fraction_digits = cursor - fraction_start;
        if (fraction_digits == 0U || fraction_digits > 9U)
            return false;
        if (!parse_decimal(value, fraction_start, fraction_digits, fractional_nanoseconds))
            return false;
        for (std::size_t index = fraction_digits; index < 9U; ++index)
            fractional_nanoseconds *= 10;
    }
    int offset_minutes = 0;
    if (cursor >= value.size())
        return false;
    if (value[cursor] == 'Z') {
        ++cursor;
    } else if ((value[cursor] == '+' || value[cursor] == '-') && cursor + 6U == value.size() &&
               value[cursor + 3U] == ':') {
        int offset_hour = 0;
        int offset_minute = 0;
        if (!parse_decimal(value, cursor + 1U, 2, offset_hour) ||
            !parse_decimal(value, cursor + 4U, 2, offset_minute) || offset_hour > 23 ||
            offset_minute > 59)
            return false;
        offset_minutes = offset_hour * 60 + offset_minute;
        if (value[cursor] == '-')
            offset_minutes = -offset_minutes;
        cursor += 6U;
    } else {
        return false;
    }
    if (cursor != value.size())
        return false;
    const int64_t seconds =
        days_from_civil(year, static_cast<unsigned>(month), static_cast<unsigned>(day)) * 86400LL +
        hour * 3600LL + minute * 60LL + second - offset_minutes * 60LL;
    // Keep whole seconds and the fractional component separate.  A direct
    // conversion to int64 nanoseconds would overflow for otherwise valid
    // ISO-8601 years beyond the representable nanosecond range (for example,
    // dates after 2262) before chronology can be checked.
    timestamp.seconds = seconds;
    timestamp.fractional_nanoseconds = fractional_nanoseconds;
    return true;
}

bool timestamp_precedes(const ParsedTimestamp &left, const ParsedTimestamp &right) {
    return left.seconds < right.seconds ||
           (left.seconds == right.seconds &&
            left.fractional_nanoseconds < right.fractional_nanoseconds);
}

bool valid_claim(const std::string &value) {
    return value == kClaimSyntheticConsistency || value == kClaimCompatibilityCrossCheck ||
           value == kClaimAwaitingCalibration || value == kClaimExploratory ||
           value == kClaimComparative || value == kClaimCalibratedPrediction ||
           value == kClaimHeldOutValidation;
}

std::string exact_source_claim(const Core::TraceSourceMode source_mode) {
    if (source_mode == Core::TraceSourceMode::SyntheticTrace)
        return kClaimSyntheticConsistency;
    if (source_mode == Core::TraceSourceMode::CompatibilityHarnessTrace)
        return kClaimCompatibilityCrossCheck;
    return {};
}

int claim_rank(const std::string &value) {
    if (value == kClaimSyntheticConsistency || value == kClaimCompatibilityCrossCheck)
        return 0;
    if (value == kClaimAwaitingCalibration)
        return 0;
    if (value == kClaimExploratory)
        return 1;
    if (value == kClaimComparative)
        return 2;
    if (value == kClaimCalibratedPrediction)
        return 3;
    if (value == kClaimHeldOutValidation)
        return 4;
    return -1;
}

std::string claim_for_rank(const int rank) {
    if (rank >= claim_rank(kClaimHeldOutValidation))
        return kClaimHeldOutValidation;
    if (rank >= claim_rank(kClaimCalibratedPrediction))
        return kClaimCalibratedPrediction;
    if (rank >= claim_rank(kClaimComparative))
        return kClaimComparative;
    if (rank >= claim_rank(kClaimExploratory))
        return kClaimExploratory;
    return kClaimAwaitingCalibration;
}

bool trusted_real_attestation_available(const CalibrationAssetRecord &asset) {
    // CA-1 deliberately has no trusted collector registry or signature
    // verifier.  The metadata fields are therefore insufficient to promote a
    // real trace.  Keep this fail-closed until DV-1 supplies a verified token.
    static_cast<void>(asset);
    return false;
}

bool same_provenance(const Core::TraceProvenance &lhs, const Core::TraceProvenance &rhs) {
    return lhs.source_mode == rhs.source_mode && lhs.calibration_level == rhs.calibration_level &&
           lhs.allowed_claim_scope == rhs.allowed_claim_scope && lhs.source_id == rhs.source_id &&
           lhs.generation_path == rhs.generation_path &&
           lhs.capture_or_generation_time == rhs.capture_or_generation_time &&
           lhs.upstream_tooling == rhs.upstream_tooling && lhs.trace_kind == rhs.trace_kind &&
           lhs.notes == rhs.notes;
}

std::string map_canonical(const std::map<std::string, std::string> &values) {
    std::ostringstream out;
    for (const auto &entry : values) {
        out << entry.first.size() << ':' << entry.first << entry.second.size() << ':'
            << entry.second;
    }
    return out.str();
}

std::string vector_canonical(std::vector<std::string> values) {
    std::sort(values.begin(), values.end());
    std::ostringstream out;
    for (const auto &value : values)
        out << value.size() << ':' << value;
    return out.str();
}

void append_canonical_field(std::ostringstream &out, const std::string &value) {
    out << value.size() << ':' << value;
}

void append_canonical_bool(std::ostringstream &out, const bool value) {
    append_canonical_field(out, value ? "true" : "false");
}

void append_canonical_uint64(std::ostringstream &out, const uint64_t value) {
    append_canonical_field(out, std::to_string(value));
}

void append_canonical_set(std::ostringstream &out, const std::set<std::string> &values) {
    const std::vector<std::string> ordered(values.begin(), values.end());
    append_canonical_field(out, vector_canonical(ordered));
}

std::string quote(const std::string &value) {
    return "\"" + Core::escape_json_string(value) + "\"";
}

std::string number(const double value) {
    if (!std::isfinite(value))
        return "null";
    std::ostringstream out;
    out << std::setprecision(17) << value;
    return out.str();
}

ContractResult from_errors(std::vector<ContractError> errors) {
    if (errors.empty())
        return Core::contract_success();
    ContractResult result;
    result.status = Core::ResultStatus::Failed;
    result.errors = std::move(errors);
    return result;
}

std::string provenance_canonical(const Core::TraceProvenance &provenance) {
    std::ostringstream out;
    append_canonical_field(out, Core::to_string(provenance.source_mode));
    append_canonical_field(out, Core::to_string(provenance.calibration_level));
    append_canonical_field(out, Core::to_string(provenance.allowed_claim_scope));
    append_canonical_field(out, provenance.source_id);
    append_canonical_field(out, provenance.generation_path);
    append_canonical_field(out, provenance.capture_or_generation_time);
    append_canonical_field(out, provenance.upstream_tooling);
    append_canonical_field(out, provenance.trace_kind);
    append_canonical_field(out, vector_canonical(provenance.notes));
    return out.str();
}

std::string asset_canonical(const CalibrationAssetRecord &asset) {
    std::ostringstream out;
    append_canonical_field(out, asset.schema_version);
    append_canonical_field(out, asset.asset_id);
    append_canonical_field(out, asset.content_path);
    append_canonical_field(out, asset.sha256);
    append_canonical_field(out, Core::to_string(asset.source_mode));
    append_canonical_field(out, asset.source_id);
    append_canonical_field(out, asset.subsystem);
    append_canonical_field(out, asset.fit_scope);
    append_canonical_field(out, asset.generation_or_collection_method);
    append_canonical_field(out, asset.tool_version);
    append_canonical_field(out, asset.hardware_environment);
    append_canonical_field(out, asset.software_environment);
    append_canonical_field(out, asset.model_id);
    append_canonical_field(out, asset.model_version);
    append_canonical_field(out, asset.engine);
    append_canonical_field(out, asset.topology);
    append_canonical_field(out, asset.input_unit);
    append_canonical_field(out, asset.observed_unit);
    append_canonical_field(out, map_canonical(asset.valid_regime));
    append_canonical_uint64(out, asset.warmup_count);
    append_canonical_field(out, asset.synchronization);
    append_canonical_field(out, asset.capture_window);
    append_canonical_uint64(out, asset.event_loss_count);
    append_canonical_field(out, number(asset.instrumentation_overhead));
    append_canonical_set(out, asset.observed_fields);
    append_canonical_set(out, asset.inferred_fields);
    append_canonical_field(out, asset.intended_use);
    append_canonical_field(out, to_string(asset.purpose));
    append_canonical_field(out, asset.allowed_claim_scope);
    append_canonical_field(out, asset.license_spdx);
    append_canonical_bool(out, asset.authenticated_collection);
    append_canonical_field(out, asset.collector_attestation);
    return out.str();
}

std::string artifact_canonical(const EvidenceArtifactIdentity &artifact) {
    std::ostringstream out;
    append_canonical_field(out, artifact.artifact_id);
    append_canonical_field(out, artifact.artifact_kind);
    append_canonical_field(out, artifact.schema_revision);
    append_canonical_field(out, artifact.content_sha256);
    append_canonical_field(out, artifact.run_id);
    append_canonical_field(out, artifact.package_id);
    append_canonical_field(out, artifact.experiment_id);
    append_canonical_field(out, artifact.physical_run_id);
    append_canonical_field(out, provenance_canonical(artifact.provenance));
    append_canonical_field(out, artifact.claim_scope);
    append_canonical_bool(out, artifact.available);
    return out.str();
}

std::string object_catalog_canonical(const EvidenceObjectCatalog &objects) {
    std::ostringstream out;
    append_canonical_field(out, "metric_ids");
    append_canonical_set(out, objects.metric_ids);
    append_canonical_field(out, "request_ids");
    append_canonical_set(out, objects.request_ids);
    append_canonical_field(out, "phase_ids");
    append_canonical_set(out, objects.phase_ids);
    append_canonical_field(out, "model_execution_call_ids");
    append_canonical_set(out, objects.model_execution_call_ids);
    append_canonical_field(out, "execution_fragment_ids");
    append_canonical_set(out, objects.execution_fragment_ids);
    append_canonical_field(out, "resource_operation_ids");
    append_canonical_set(out, objects.resource_operation_ids);
    append_canonical_field(out, "model_parameter_ids");
    append_canonical_set(out, objects.model_parameter_ids);
    append_canonical_field(out, "validation_check_ids");
    append_canonical_set(out, objects.validation_check_ids);
    append_canonical_field(out, "resource_operation_kinds");
    for (const auto &resource : objects.resource_operation_kinds) {
        append_canonical_field(out, resource.first);
        append_canonical_field(out, resource.second);
    }
    append_canonical_field(out, "conflicting_resource_operation_ids");
    append_canonical_set(out, objects.conflicting_resource_operation_ids);
    append_canonical_field(out, "conflicting_operation_identity_ids");
    append_canonical_set(out, objects.conflicting_operation_identity_ids);
    append_canonical_field(out, "unresolved_subject_references");
    append_canonical_set(out, objects.unresolved_subject_references);
    append_canonical_field(out, "conflicting_subject_phase_references");
    append_canonical_set(out, objects.conflicting_subject_phase_references);
    append_canonical_field(out, "duplicate_request_ids");
    append_canonical_set(out, objects.duplicate_request_ids);
    append_canonical_field(out, "duplicate_validation_check_ids");
    append_canonical_set(out, objects.duplicate_validation_check_ids);
    for (const auto &edge : objects.relationship_edges) {
        append_canonical_field(out, "relationship_edge");
        append_canonical_field(out, edge.first);
        append_canonical_field(out, edge.second);
    }
    return out.str();
}

bool object_catalog_empty(const EvidenceObjectCatalog &objects) {
    return objects.metric_ids.empty() && objects.request_ids.empty() && objects.phase_ids.empty() &&
           objects.model_execution_call_ids.empty() && objects.execution_fragment_ids.empty() &&
           objects.resource_operation_ids.empty() && objects.model_parameter_ids.empty() &&
           objects.validation_check_ids.empty() && objects.relationship_edges.empty() &&
           objects.conflicting_resource_operation_ids.empty() &&
           objects.conflicting_operation_identity_ids.empty() &&
           objects.unresolved_subject_references.empty() &&
           objects.conflicting_subject_phase_references.empty() &&
           objects.duplicate_request_ids.empty() && objects.duplicate_validation_check_ids.empty();
}

std::string catalog_node_key(const std::string &kind, const std::string &id) {
    std::ostringstream out;
    append_canonical_field(out, kind);
    append_canonical_field(out, id);
    return out.str();
}

void add_catalog_relationship(EvidenceObjectCatalog &catalog, const std::string &lhs,
                              const std::string &rhs) {
    if (lhs.empty() || rhs.empty() || lhs == rhs)
        return;
    if (lhs < rhs)
        catalog.relationship_edges.emplace(lhs, rhs);
    else
        catalog.relationship_edges.emplace(rhs, lhs);
}

void connect_catalog_nodes(EvidenceObjectCatalog &catalog, const std::vector<std::string> &nodes) {
    for (std::size_t lhs = 0; lhs < nodes.size(); ++lhs)
        for (std::size_t rhs = lhs + 1; rhs < nodes.size(); ++rhs)
            add_catalog_relationship(catalog, nodes[lhs], nodes[rhs]);
}

void add_subject_to_catalog(EvidenceObjectCatalog &catalog,
                            const Core::StructuredSubjectRef &subject) {
    std::vector<std::string> nodes;
    if (!subject.request_id.empty())
        catalog.request_ids.insert(subject.request_id);
    if (!subject.request_id.empty())
        nodes.push_back(catalog_node_key("request", subject.request_id));
    if (!subject.phase_id.empty())
        catalog.phase_ids.insert(subject.phase_id);
    if (!subject.phase_id.empty())
        nodes.push_back(catalog_node_key("phase", subject.phase_id));
    if (!subject.id.empty()) {
        nodes.push_back(catalog_node_key(subject.kind, subject.id));
        if (subject.kind == "metric")
            catalog.metric_ids.insert(subject.id);
        else if (subject.kind == "request")
            catalog.request_ids.insert(subject.id);
        else if (subject.kind == "phase" || subject.kind == "stage")
            catalog.phase_ids.insert(subject.id);
        else if (subject.kind == "model_execution_call")
            catalog.model_execution_call_ids.insert(subject.id);
        else if (subject.kind == "execution_fragment")
            catalog.execution_fragment_ids.insert(subject.id);
        else if (subject.kind == "resource_operation")
            catalog.resource_operation_ids.insert(subject.id);
        else if (subject.kind == "model_parameter")
            catalog.model_parameter_ids.insert(subject.id);
    }
    connect_catalog_nodes(catalog, nodes);
}

void add_evidence_ref_to_catalog(EvidenceObjectCatalog &catalog,
                                 const Core::StructuredEvidenceRef &evidence) {
    add_subject_to_catalog(catalog, evidence.subject);
}

void add_stage_to_catalog(EvidenceObjectCatalog &catalog,
                          const Core::S7ExecutionEnvelopeStage &stage) {
    const std::string stage_node = catalog_node_key("phase", stage.stage_id);
    if (!stage.stage_id.empty()) {
        catalog.phase_ids.insert(stage.stage_id);
    }
    for (const auto &subject : stage.subject_refs)
        add_subject_to_catalog(catalog, subject);
    for (const auto &evidence : stage.evidence_refs)
        add_evidence_ref_to_catalog(catalog, evidence);
    if (!stage.stage_id.empty()) {
        for (const auto &subject : stage.subject_refs) {
            if (!subject.id.empty())
                add_catalog_relationship(catalog, stage_node,
                                         catalog_node_key(subject.kind, subject.id));
            if (!subject.request_id.empty())
                add_catalog_relationship(catalog, stage_node,
                                         catalog_node_key("request", subject.request_id));
        }
    }
}

bool same_object_catalog(const EvidenceObjectCatalog &lhs, const EvidenceObjectCatalog &rhs) {
    return lhs.metric_ids == rhs.metric_ids && lhs.request_ids == rhs.request_ids &&
           lhs.phase_ids == rhs.phase_ids &&
           lhs.model_execution_call_ids == rhs.model_execution_call_ids &&
           lhs.execution_fragment_ids == rhs.execution_fragment_ids &&
           lhs.resource_operation_ids == rhs.resource_operation_ids &&
           lhs.model_parameter_ids == rhs.model_parameter_ids &&
           lhs.validation_check_ids == rhs.validation_check_ids &&
           lhs.resource_operation_kinds == rhs.resource_operation_kinds &&
           lhs.relationship_edges == rhs.relationship_edges &&
           lhs.conflicting_resource_operation_ids == rhs.conflicting_resource_operation_ids &&
           lhs.conflicting_operation_identity_ids == rhs.conflicting_operation_identity_ids &&
           lhs.unresolved_subject_references == rhs.unresolved_subject_references &&
           lhs.conflicting_subject_phase_references == rhs.conflicting_subject_phase_references &&
           lhs.duplicate_request_ids == rhs.duplicate_request_ids &&
           lhs.duplicate_validation_check_ids == rhs.duplicate_validation_check_ids;
}

bool link_nodes_connected(const EvidenceObjectCatalog &catalog, const EvidenceChainLink &link) {
    const std::string request = catalog_node_key("request", link.request_id);
    const std::string phase = catalog_node_key("phase", link.phase_id);
    const std::string metric = catalog_node_key("metric", link.metric_id);
    const std::string call = catalog_node_key("model_execution_call", link.model_execution_call_id);
    const std::string fragment = catalog_node_key("execution_fragment", link.execution_fragment_id);
    const std::string operation =
        catalog_node_key("resource_operation", link.resource_operation_id);
    const std::string parameter = catalog_node_key("model_parameter", link.model_parameter_id);
    const std::string check = catalog_node_key("validation_check", link.validation_check_id);
    const auto has_edge = [&catalog](const std::string &lhs, const std::string &rhs) {
        return catalog.relationship_edges.find(std::minmax(lhs, rhs)) !=
               catalog.relationship_edges.end();
    };
    // The shared phase is insufficient evidence for a cross-request hop.
    // Require each semantic object to bind directly to the link's request,
    // then require the execution and validation hops themselves.
    return has_edge(request, metric) && has_edge(request, phase) && has_edge(request, call) &&
           has_edge(request, fragment) && has_edge(request, operation) &&
           has_edge(request, parameter) && has_edge(request, check) && has_edge(check, metric) &&
           has_edge(phase, call) && has_edge(call, fragment) && has_edge(fragment, operation);
}

std::string evidence_link_canonical(const EvidenceChainLink &link) {
    std::ostringstream out;
    append_canonical_field(out, link.link_id);
    append_canonical_field(out, link.metric_id);
    append_canonical_field(out, link.request_id);
    append_canonical_field(out, link.phase_id);
    append_canonical_field(out, link.model_execution_call_id);
    append_canonical_field(out, link.execution_fragment_id);
    append_canonical_field(out, link.resource_operation_id);
    append_canonical_field(out, link.resource_kind);
    append_canonical_field(out, link.model_parameter_id);
    append_canonical_field(out, link.calibration_asset_id);
    append_canonical_field(out, link.validation_check_id);
    append_canonical_field(out, link.computation);
    // Keep the v1 canonical identity byte-for-byte compatible for legacy
    // links.  A non-empty observation identity is an explicit extension and
    // therefore intentionally participates in the identity.
    if (!link.observation_id.empty())
        append_canonical_field(out, link.observation_id);
    return out.str();
}

void validate_artifact_identity(const RunManifest &manifest,
                                const EvidenceArtifactIdentity &artifact,
                                std::vector<ContractError> &errors, const std::string &path) {
    if (artifact.artifact_id.empty() || artifact.artifact_kind.empty() ||
        artifact.schema_revision.empty()) {
        add_error(errors, "CA1_ARTIFACT_IDENTITY_INCOMPLETE",
                  "available evidence artifacts require stable id, kind, and schema revision",
                  path);
    }
    if (artifact.available && !is_sha256(artifact.content_sha256))
        add_error(errors, "CA1_ARTIFACT_CONTENT_SHA256_INVALID",
                  "available evidence artifacts must declare a lowercase content SHA-256",
                  path + "/content_sha256");
    const std::string expected_schema = expected_artifact_schema(artifact.artifact_kind);
    if (!expected_schema.empty() && artifact.schema_revision != expected_schema)
        add_error(errors, "CA1_ARTIFACT_SCHEMA_KIND_MISMATCH",
                  "artifact schema revision must match its payload kind",
                  path + "/schema_revision");
    if (artifact.run_id != manifest.run_id || artifact.package_id != manifest.package_id ||
        artifact.experiment_id != manifest.experiment_id ||
        artifact.physical_run_id != manifest.physical_run_id) {
        add_error(errors, "CA1_ARTIFACT_RUN_BINDING_MISMATCH",
                  "artifact identity must bind the run, package, experiment, and physical run",
                  path);
    }
    if (!same_provenance(artifact.provenance, manifest.provenance)) {
        add_error(errors, "CA1_ARTIFACT_PROVENANCE_MISMATCH",
                  "all evidence artifacts must preserve the run provenance tuple", path);
    }
    if (artifact.available && artifact.claim_scope.empty()) {
        add_error(errors, "CA1_ARTIFACT_CLAIM_SCOPE_MISSING",
                  "available evidence artifacts must declare an allowed claim scope", path);
    } else if (!artifact.claim_scope.empty() && !valid_claim(artifact.claim_scope)) {
        add_error(errors, "CA1_ARTIFACT_CLAIM_SCOPE_INVALID",
                  "artifact claim scope is not a recognized CA-1 scope", path);
    }
}

Core::ContractResult validate_run_bound_artifact_content(const CalibrationEvidenceBundle &bundle,
                                                         const Core::MetricsReport &metrics,
                                                         const Core::TailCauseChainReport *tail,
                                                         const Core::S7ExecutionEnvelope &envelope,
                                                         const Core::ValidationReport &validation) {
    std::vector<ContractError> errors;
    std::set<std::string> verified_report_kinds;
    for (std::size_t index = 0; index < bundle.artifacts.size(); ++index) {
        const EvidenceArtifactIdentity &artifact = bundle.artifacts[index];
        if (!artifact.available)
            continue;
        std::string payload;
        std::string payload_schema;
        try {
            if (artifact.artifact_kind == "metrics" || artifact.artifact_kind == "metrics_report") {
                payload = Core::to_json(metrics);
                payload_schema = metrics.schema_version;
            } else if (artifact.artifact_kind == "tail_cause_chain_report" && tail != nullptr) {
                payload = Core::to_json(*tail);
                payload_schema = tail->schema_version;
            } else if (artifact.artifact_kind == "execution_envelope") {
                payload = Core::to_json(envelope);
                payload_schema = envelope.schema_version;
            } else if (artifact.artifact_kind == "validation_report") {
                payload = Core::to_json(validation);
                payload_schema = validation.schema_version;
            }
        } catch (const std::exception &) {
            add_error(errors, "CA1_ARTIFACT_CONTENT_UNVERIFIABLE",
                      "available artifact content could not be serialized",
                      "/artifacts/" + std::to_string(index) + "/artifact_kind");
            continue;
        }
        if (payload.empty()) {
            add_error(errors, "CA1_ARTIFACT_CONTENT_UNVERIFIABLE",
                      "available artifact kind has no run-bound content serializer",
                      "/artifacts/" + std::to_string(index) + "/artifact_kind");
        } else if (payload_schema != expected_artifact_schema(artifact.artifact_kind)) {
            add_error(errors, "CA1_ARTIFACT_PAYLOAD_SCHEMA_MISMATCH",
                      "run-bound report schema must match the artifact payload kind",
                      "/artifacts/" + std::to_string(index) + "/schema_revision");
        } else if (sha256_content(payload) != artifact.content_sha256) {
            add_error(errors, "CA1_ARTIFACT_CONTENT_SHA256_MISMATCH",
                      "artifact content digest does not match the run-bound report payload",
                      "/artifacts/" + std::to_string(index) + "/content_sha256");
        } else if (artifact.artifact_kind == "metrics" ||
                   artifact.artifact_kind == "metrics_report") {
            verified_report_kinds.insert("metrics");
        } else if (artifact.artifact_kind == "execution_envelope") {
            verified_report_kinds.insert("execution_envelope");
        } else if (artifact.artifact_kind == "validation_report") {
            verified_report_kinds.insert("validation_report");
        } else if (artifact.artifact_kind == "tail_cause_chain_report") {
            verified_report_kinds.insert("tail_cause_chain_report");
        }
    }
    const bool tail_contributes_lineage =
        tail != nullptr && (!tail->cause_chain.empty() || !tail->attribution_ranking.empty());
    if (!bundle.evidence_links.empty() || !bundle.objects.metric_ids.empty() ||
        !bundle.objects.validation_check_ids.empty() || tail_contributes_lineage) {
        const std::pair<const char *, const char *> required[] = {
            {"metrics", "metrics report"},
            {"execution_envelope", "execution envelope"},
            {"validation_report", "validation report"},
        };
        for (const auto &report : required)
            if (verified_report_kinds.find(report.first) == verified_report_kinds.end())
                add_error(errors, "CA1_ARTIFACT_REPORT_MISSING",
                          std::string("evidence chain requires a verified ") + report.second +
                              " artifact",
                          "/artifacts");
        if (tail_contributes_lineage &&
            verified_report_kinds.find("tail_cause_chain_report") == verified_report_kinds.end())
            add_error(errors, "CA1_ARTIFACT_REPORT_MISSING",
                      "evidence chain requires a verified tail cause-chain report artifact",
                      "/artifacts");
    }
    return from_errors(std::move(errors));
}

const EvidenceArtifactIdentity *
find_available_artifact(const CalibrationEvidenceBundle &bundle,
                        const Core::StructuredEvidenceRef &reference) {
    for (const auto &artifact : bundle.artifacts)
        if (artifact.artifact_id == reference.artifact_id && artifact.available)
            return &artifact;
    return nullptr;
}

bool decode_json_pointer_token(const std::string &encoded, std::string &decoded) {
    decoded.clear();
    for (std::size_t index = 0; index < encoded.size(); ++index) {
        if (encoded[index] != '~') {
            decoded.push_back(encoded[index]);
            continue;
        }
        if (index + 1U >= encoded.size() ||
            (encoded[index + 1U] != '0' && encoded[index + 1U] != '1'))
            return false;
        decoded.push_back(encoded[++index] == '0' ? '~' : '/');
    }
    return true;
}

const Core::JsonValue *resolve_json_pointer(const Core::JsonValue &root,
                                            const std::string &pointer) {
    if (pointer.empty())
        return &root;
    if (pointer.front() != '/')
        return nullptr;
    const Core::JsonValue *current = &root;
    std::size_t cursor = 1U;
    while (true) {
        const std::size_t slash = pointer.find('/', cursor);
        const std::string encoded =
            pointer.substr(cursor, slash == std::string::npos ? std::string::npos : slash - cursor);
        std::string token;
        if (!decode_json_pointer_token(encoded, token))
            return nullptr;
        if (current->is_object()) {
            const auto it = current->as_object().find(token);
            if (it == current->as_object().end())
                return nullptr;
            current = &it->second;
        } else if (current->is_array()) {
            if (token.empty() || (token.size() > 1U && token.front() == '0'))
                return nullptr;
            std::size_t value = 0U;
            for (const char digit : token) {
                if (!std::isdigit(static_cast<unsigned char>(digit)))
                    return nullptr;
                const std::size_t next = value * 10U + static_cast<std::size_t>(digit - '0');
                if (next < value)
                    return nullptr;
                value = next;
            }
            if (value >= current->as_array().size())
                return nullptr;
            current = &current->as_array()[value];
        } else {
            return nullptr;
        }
        if (slash == std::string::npos)
            return current;
        cursor = slash + 1U;
    }
}

bool subject_matches_json(const Core::JsonValue &value, const Core::StructuredSubjectRef &subject) {
    if (subject.id.empty() && subject.request_id.empty() && subject.phase_id.empty())
        return true;
    if (!value.is_object())
        return value.is_string() && !subject.id.empty() && value.as_string() == subject.id;
    const auto &object = value.as_object();
    const auto matches = [&object](const char *key, const std::string &expected) {
        if (expected.empty())
            return true;
        const auto it = object.find(key);
        return it != object.end() && it->second.is_string() && it->second.as_string() == expected;
    };
    if (!subject.id.empty()) {
        std::vector<const char *> id_keys;
        if (subject.kind == "request")
            id_keys = {"request_id"};
        else if (subject.kind == "metric")
            id_keys = {"metric_id", "metric_kind", "id"};
        else if (subject.kind == "phase" || subject.kind == "fabric_phase")
            id_keys = {"phase_id", "stage_id", "id"};
        else if (subject.kind == "stage")
            id_keys = {"stage_id", "phase_id", "id"};
        else if (subject.kind == "model_execution_call")
            id_keys = {"call_id", "model_execution_call_id", "id"};
        else if (subject.kind == "execution_fragment")
            id_keys = {"fragment_id", "execution_fragment_id", "id"};
        else if (subject.kind == "resource_operation")
            id_keys = {"operation_id", "resource_operation_id", "id"};
        else if (subject.kind == "validation_check")
            id_keys = {"check_id", "validation_check_id", "id"};
        else if (subject.kind == "model_parameter")
            id_keys = {"parameter_id", "model_parameter_id", "id"};
        else if (subject.kind == "attribution")
            id_keys = {"attribution_id", "id"};
        else if (subject.kind == "cause")
            id_keys = {"cause_id", "id"};
        else if (subject.kind == "memory_event")
            id_keys = {"memory_event_id", "id"};
        else if (subject.kind == "device_task")
            id_keys = {"device_task_id", "id"};
        else if (subject.kind == "collective")
            id_keys = {"collective_id", "id"};
        else
            id_keys = {"id"};
        bool id_found = false;
        for (const char *key : id_keys) {
            if (object.find(key) != object.end()) {
                id_found = true;
                if (matches(key, subject.id))
                    break;
                return false;
            }
        }
        if (!id_found)
            return false;
    }
    if (!matches("request_id", subject.request_id))
        return false;
    if (subject.phase_id.empty())
        return true;
    const auto phase_it = object.find("phase_id");
    if (phase_it != object.end())
        return phase_it->second.is_string() && phase_it->second.as_string() == subject.phase_id;
    const auto stage_it = object.find("stage_id");
    return stage_it != object.end() && stage_it->second.is_string() &&
           stage_it->second.as_string() == subject.phase_id;
}

Core::ContractResult validate_run_bound_evidence_references(
    const CalibrationEvidenceBundle &bundle, const Core::MetricsReport &metrics,
    const Core::TailCauseChainReport *tail, const Core::S7ExecutionEnvelope &envelope,
    const Core::ValidationReport &validation) {
    std::vector<ContractError> errors;
    std::map<std::string, Core::JsonValue> payloads;
    for (const auto &artifact : bundle.artifacts) {
        if (!artifact.available || artifact.artifact_id.empty())
            continue;
        std::string payload;
        if (artifact.artifact_kind == "metrics" || artifact.artifact_kind == "metrics_report")
            payload = Core::to_json(metrics);
        else if (artifact.artifact_kind == "tail_cause_chain_report" && tail != nullptr)
            payload = Core::to_json(*tail);
        else if (artifact.artifact_kind == "execution_envelope")
            payload = Core::to_json(envelope);
        else if (artifact.artifact_kind == "validation_report")
            payload = Core::to_json(validation);
        if (payload.empty())
            continue;
        try {
            payloads.emplace(artifact.artifact_id, Core::JsonParser(payload).parse());
        } catch (const std::exception &) {
            add_error(errors, "CA1_EVIDENCE_REFERENCE_PAYLOAD_UNPARSEABLE",
                      "referenced artifact payload could not be parsed as JSON",
                      "/artifacts/" + artifact.artifact_id);
        }
    }
    const auto validate_reference = [&](const Core::StructuredEvidenceRef &reference,
                                        const std::string &path) {
        if (reference.run_id.empty() && reference.artifact_id.empty() &&
            reference.schema_identity.empty() && reference.json_pointer.empty())
            return;
        if (reference.run_id != bundle.run_manifest.run_id)
            add_error(errors, "CA1_EVIDENCE_REFERENCE_RUN_MISMATCH",
                      "evidence reference run_id must match the run manifest", path + "/run_id");
        const EvidenceArtifactIdentity *artifact = find_available_artifact(bundle, reference);
        if (artifact == nullptr) {
            add_error(errors, "CA1_EVIDENCE_REFERENCE_ARTIFACT_UNRESOLVED",
                      "evidence reference must resolve to an available artifact",
                      path + "/artifact_id");
            return;
        }
        if (reference.schema_identity != artifact->schema_revision)
            add_error(errors, "CA1_EVIDENCE_REFERENCE_SCHEMA_MISMATCH",
                      "evidence reference schema must match the referenced artifact",
                      path + "/schema_identity");
        if (reference.json_pointer.empty() || reference.json_pointer.front() != '/') {
            add_error(errors, "CA1_EVIDENCE_REFERENCE_POINTER_INVALID",
                      "evidence reference json_pointer must be an absolute JSON pointer",
                      path + "/json_pointer");
            return;
        }
        const auto payload_it = payloads.find(reference.artifact_id);
        if (payload_it == payloads.end())
            return;
        const Core::JsonValue *resolved =
            resolve_json_pointer(payload_it->second, reference.json_pointer);
        if (resolved == nullptr) {
            add_error(errors, "CA1_EVIDENCE_REFERENCE_POINTER_UNRESOLVED",
                      "evidence reference json_pointer does not resolve in the artifact payload",
                      path + "/json_pointer");
            return;
        }
        if (!subject_matches_json(*resolved, reference.subject))
            add_error(errors, "CA1_EVIDENCE_REFERENCE_SUBJECT_MISMATCH",
                      "evidence reference pointer does not identify its declared subject",
                      path + "/subject");
    };
    for (std::size_t index = 0; index < envelope.stages.size(); ++index)
        for (std::size_t ref_index = 0; ref_index < envelope.stages[index].evidence_refs.size();
             ++ref_index)
            validate_reference(envelope.stages[index].evidence_refs[ref_index],
                               "/execution_envelope/stages/" + std::to_string(index) +
                                   "/evidence_refs/" + std::to_string(ref_index));
    for (std::size_t index = 0; index < envelope.evidence_refs.size(); ++index)
        validate_reference(envelope.evidence_refs[index],
                           "/execution_envelope/evidence_refs/" + std::to_string(index));
    for (std::size_t index = 0; index < validation.checks.size(); ++index)
        for (std::size_t ref_index = 0; ref_index < validation.checks[index].evidence_refs.size();
             ++ref_index)
            validate_reference(validation.checks[index].evidence_refs[ref_index],
                               "/validation/checks/" + std::to_string(index) + "/evidence_refs/" +
                                   std::to_string(ref_index));
    if (tail != nullptr) {
        for (std::size_t index = 0; index < tail->cause_chain.size(); ++index)
            for (std::size_t ref_index = 0;
                 ref_index < tail->cause_chain[index].evidence_refs.size(); ++ref_index)
                validate_reference(tail->cause_chain[index].evidence_refs[ref_index],
                                   "/tail/cause_chain/" + std::to_string(index) +
                                       "/evidence_refs/" + std::to_string(ref_index));
        for (std::size_t index = 0; index < tail->attribution_ranking.size(); ++index)
            for (std::size_t ref_index = 0;
                 ref_index < tail->attribution_ranking[index].evidence_refs.size(); ++ref_index)
                validate_reference(tail->attribution_ranking[index].evidence_refs[ref_index],
                                   "/tail/attribution_ranking/" + std::to_string(index) +
                                       "/evidence_refs/" + std::to_string(ref_index));
    }
    return from_errors(std::move(errors));
}

} // namespace

Core::ContractResult validate_run_manifest(const RunManifest &manifest) {
    std::vector<ContractError> errors;
    if (manifest.schema_version != kRunManifestSchemaVersion)
        add_error(errors, "CA1_RUN_MANIFEST_SCHEMA_UNSUPPORTED", "unsupported run manifest schema",
                  "/run_manifest/schema_version");
    const std::pair<const std::string *, const char *> required[] = {
        {&manifest.run_id, "run_id"},
        {&manifest.git_commit, "git_commit"},
        {&manifest.engine_type, "engine_type"},
        {&manifest.engine_semantic_version, "engine_semantic_version"},
        {&manifest.model_id, "model_id"},
        {&manifest.model_version, "model_version"},
        {&manifest.package_id, "package_id"},
        {&manifest.experiment_id, "experiment_id"},
        {&manifest.physical_run_id, "physical_run_id"},
        {&manifest.gpu_model, "gpu_model"},
        {&manifest.driver_version, "driver_version"},
        {&manifest.cuda_version, "cuda_version"},
        {&manifest.communication_library, "communication_library"},
        {&manifest.topology, "topology"},
        {&manifest.fidelity_policy, "fidelity_policy"},
        {&manifest.synchronization, "synchronization"},
        {&manifest.capture_window, "capture_window"},
        {&manifest.started_at, "started_at"},
        {&manifest.finished_at, "finished_at"},
    };
    for (const auto &field : required) {
        if (!nonempty(*field.first))
            add_error(errors, "CA1_RUN_MANIFEST_FIELD_MISSING", "run manifest field is required",
                      std::string("/run_manifest/") + field.second);
    }
    const std::pair<const std::string *, const char *> hashes[] = {
        {&manifest.trace_sha256, "trace_sha256"},
        {&manifest.topology_sha256, "topology_sha256"},
        {&manifest.parameter_sha256, "parameter_sha256"},
        {&manifest.configuration_sha256, "configuration_sha256"},
    };
    for (const auto &field : hashes) {
        if (!is_sha256(*field.first))
            add_error(errors, "CA1_RUN_MANIFEST_SHA256_INVALID",
                      "run manifest inputs must use a lowercase SHA-256 digest",
                      std::string("/run_manifest/") + field.second);
    }
    const char *boundary_names[] = {"prefill", "decode", "kv", "network", "request_metrics"};
    for (const char *name : boundary_names) {
        const auto it = manifest.timing_boundaries.find(name);
        if (it == manifest.timing_boundaries.end() || it->second.empty())
            add_error(errors, "CA1_RUN_MANIFEST_TIMING_BOUNDARY_MISSING",
                      "run manifest must declare every timing boundary",
                      std::string("/run_manifest/timing_boundaries/") + name);
    }
    ParsedTimestamp started_at;
    ParsedTimestamp finished_at;
    const bool valid_started_at = parse_timestamp(manifest.started_at, started_at);
    const bool valid_finished_at = parse_timestamp(manifest.finished_at, finished_at);
    if (!valid_started_at)
        add_error(errors, "CA1_RUN_MANIFEST_TIMESTAMP_INVALID",
                  "run start time must use ISO-8601 with an explicit timezone",
                  "/run_manifest/started_at");
    if (!valid_finished_at)
        add_error(errors, "CA1_RUN_MANIFEST_TIMESTAMP_INVALID",
                  "run finish time must use ISO-8601 with an explicit timezone",
                  "/run_manifest/finished_at");
    if (valid_started_at && valid_finished_at && timestamp_precedes(finished_at, started_at))
        add_error(errors, "CA1_RUN_MANIFEST_TIME_ORDER_INVALID",
                  "run finished time must not precede start time", "/run_manifest/finished_at");
    const auto engine_profile = Runtime::EngineSemanticProfileRegistry::load(
        manifest.engine_type, manifest.engine_semantic_version);
    if (!engine_profile.succeeded())
        add_error(errors, "CA1_RUN_MANIFEST_ENGINE_PROFILE_MISMATCH",
                  "run manifest engine type and semantic profile version must identify a supported "
                  "pair",
                  "/run_manifest/engine_semantic_version");
    if (!finite_nonnegative(manifest.instrumentation_overhead))
        add_error(errors, "CA1_RUN_MANIFEST_OVERHEAD_INVALID",
                  "instrumentation overhead must be finite and non-negative",
                  "/run_manifest/instrumentation_overhead");
    if (manifest.provenance.source_mode == Core::TraceSourceMode::Unknown ||
        manifest.provenance.source_id.empty() || manifest.provenance.generation_path.empty() ||
        manifest.provenance.allowed_claim_scope == Core::AllowedClaimScope::Unknown)
        add_error(errors, "CA1_RUN_MANIFEST_PROVENANCE_INCOMPLETE",
                  "run manifest provenance must identify source and generation path",
                  "/run_manifest/provenance");
    const std::string manifest_claim =
        manifest.requested_claim_scope.empty()
            ? Core::to_string(manifest.provenance.allowed_claim_scope)
            : manifest.requested_claim_scope;
    if (!calibration_level_compatible(manifest.provenance.source_mode,
                                      manifest.provenance.calibration_level, manifest_claim))
        add_error(errors, "CA1_RUN_MANIFEST_CALIBRATION_LEVEL_INVALID",
                  "run provenance calibration level is unknown or incompatible with source and "
                  "claim scope",
                  "/run_manifest/provenance/calibration_level");
    if (!manifest.requested_claim_scope.empty() && !valid_claim(manifest.requested_claim_scope))
        add_error(errors, "CA1_RUN_MANIFEST_CLAIM_SCOPE_INVALID",
                  "requested claim scope is not recognized", "/run_manifest/requested_claim_scope");
    std::set<std::string> run_ids;
    for (const auto &run_id : manifest.participating_run_ids) {
        if (run_id.empty() || !run_ids.insert(run_id).second)
            add_error(errors, "CA1_RUN_MANIFEST_RUN_ID_DUPLICATE",
                      "participating run identities must be nonempty and unique",
                      "/run_manifest/participating_run_ids");
    }
    if (!manifest.participating_run_ids.empty() && run_ids.find(manifest.run_id) == run_ids.end())
        add_error(errors, "CA1_RUN_MANIFEST_PRIMARY_RUN_ID_MISSING",
                  "participating run identities must include run_id",
                  "/run_manifest/participating_run_ids");
    return from_errors(std::move(errors));
}

Core::ContractResult
validate_calibration_asset_records(const std::vector<CalibrationAssetRecord> &assets,
                                   const bool verify_files) {
    std::vector<ContractError> errors;
    std::set<std::string> ids;
    std::map<std::string, CalibrationAssetPurpose> hashes;
    std::map<std::pair<std::string, std::string>, std::pair<std::string, std::string>> scope_units;
    for (std::size_t index = 0; index < assets.size(); ++index) {
        const CalibrationAssetRecord &asset = assets[index];
        const std::string path = "/assets/" + std::to_string(index);
        if (asset.schema_version != kCalibrationAssetRecordSchemaVersion)
            add_error(errors, "CA1_ASSET_SCHEMA_UNSUPPORTED", "unsupported asset record schema",
                      path);
        const std::pair<const std::string *, const char *> required[] = {
            {&asset.asset_id, "asset_id"},
            {&asset.content_path, "content_path"},
            {&asset.source_id, "source_id"},
            {&asset.subsystem, "subsystem"},
            {&asset.fit_scope, "fit_scope"},
            {&asset.generation_or_collection_method, "generation_or_collection_method"},
            {&asset.tool_version, "tool_version"},
            {&asset.hardware_environment, "hardware_environment"},
            {&asset.software_environment, "software_environment"},
            {&asset.model_id, "model_id"},
            {&asset.model_version, "model_version"},
            {&asset.engine, "engine"},
            {&asset.topology, "topology"},
            {&asset.input_unit, "input_unit"},
            {&asset.observed_unit, "observed_unit"},
            {&asset.synchronization, "synchronization"},
            {&asset.capture_window, "capture_window"},
            {&asset.intended_use, "intended_use"},
            {&asset.license_spdx, "license_spdx"},
        };
        for (const auto &field : required) {
            if (!nonempty(*field.first))
                add_error(errors, "CA1_ASSET_FIELD_MISSING", "asset metadata field is required",
                          path + "/" + field.second);
        }
        if (!is_sha256(asset.sha256))
            add_error(errors, "CA1_ASSET_SHA256_INVALID", "asset must declare a lowercase SHA-256",
                      path + "/sha256");
        if (asset.source_mode == Core::TraceSourceMode::Unknown)
            add_error(errors, "CA1_ASSET_SOURCE_MODE_MISSING", "asset source mode is required",
                      path + "/source_mode");
        if (asset.valid_regime.empty())
            add_error(errors, "CA1_ASSET_VALID_REGIME_MISSING", "asset valid regime is required",
                      path + "/valid_regime");
        const auto scope_key = std::make_pair(asset.subsystem, asset.fit_scope);
        const auto unit_it = scope_units.find(scope_key);
        if (unit_it != scope_units.end() && (unit_it->second.first != asset.input_unit ||
                                             unit_it->second.second != asset.observed_unit))
            add_error(errors, "CA1_ASSET_UNIT_MISMATCH",
                      "assets in one calibration scope must use the same input and observed units",
                      path + "/input_unit");
        scope_units.emplace(scope_key, std::make_pair(asset.input_unit, asset.observed_unit));
        if (asset.observed_fields.empty() && asset.inferred_fields.empty())
            add_error(errors, "CA1_ASSET_FIELD_PROVENANCE_MISSING",
                      "asset must list observed or inferred fields", path + "/observed_fields");
        for (const auto &field : asset.observed_fields) {
            if (asset.inferred_fields.find(field) != asset.inferred_fields.end()) {
                std::string field_path = path;
                field_path += "/fields/";
                field_path += field;
                add_error(errors, "CA1_ASSET_OBSERVED_INFERRED_CONFLICT",
                          "a field cannot be both observed and inferred", field_path);
            }
        }
        if (!valid_claim(asset.allowed_claim_scope))
            add_error(errors, "CA1_ASSET_CLAIM_SCOPE_INVALID",
                      "asset claim scope is not recognized", path + "/allowed_claim_scope");
        const std::string required_source_scope = exact_source_claim(asset.source_mode);
        if (!required_source_scope.empty() && asset.allowed_claim_scope != required_source_scope)
            add_error(errors, "CA1_ASSET_SOURCE_CLAIM_SCOPE_MISMATCH",
                      "non-real assets must use the exact source-specific evidence scope",
                      path + "/allowed_claim_scope");
        if (asset.source_mode == Core::TraceSourceMode::RealTrace &&
            (asset.allowed_claim_scope == kClaimCalibratedPrediction ||
             asset.allowed_claim_scope == kClaimHeldOutValidation) &&
            !trusted_real_attestation_available(asset))
            add_error(errors, "CA1_REAL_ASSET_ATTESTATION_MISSING",
                      "real calibration claims require a trusted collector attestation verifier",
                      path + "/collector_attestation");
        if (!finite_nonnegative(asset.instrumentation_overhead))
            add_error(errors, "CA1_ASSET_OVERHEAD_INVALID",
                      "asset overhead must be finite and non-negative",
                      path + "/instrumentation_overhead");
        if (!ids.insert(asset.asset_id).second)
            add_error(errors, "CA1_ASSET_ID_DUPLICATE", "asset IDs must be unique",
                      path + "/asset_id");
        const auto hash_it = hashes.find(asset.sha256);
        if (hash_it != hashes.end() && hash_it->second != asset.purpose)
            add_error(errors, "CA1_CALIBRATION_HELD_OUT_HASH_REUSE",
                      "one asset digest cannot be used by both calibration and held-out lanes",
                      path + "/sha256");
        hashes.emplace(asset.sha256, asset.purpose);
        if (verify_files) {
            try {
                const std::string actual = sha256_file(asset.content_path);
                if (actual.empty() || actual != asset.sha256)
                    add_error(errors, "CA1_ASSET_SHA256_MISMATCH",
                              "asset content does not match its registered SHA-256",
                              path + "/sha256");
            } catch (const std::exception &) {
                add_error(errors, "CA1_ASSET_SHA256_MISMATCH",
                          "asset content could not be verified against its registered SHA-256",
                          path + "/content_path");
            }
        }
    }
    return from_errors(std::move(errors));
}

EvidenceObjectCatalog build_evidence_object_catalog(const Core::MetricsReport &metrics,
                                                    const Core::TailCauseChainReport *tail,
                                                    const Core::S7ExecutionEnvelope &envelope,
                                                    const Core::ValidationReport &validation) {
    EvidenceObjectCatalog catalog;
    std::set<std::string> authoritative_request_ids;
    std::set<std::string> authoritative_metric_ids;
    std::set<std::string> authoritative_phase_ids;
    std::set<std::string> authoritative_call_ids;
    std::set<std::string> authoritative_fragment_ids;
    std::set<std::string> authoritative_operation_ids;
    std::set<std::string> authoritative_check_ids;
    for (const auto &request : metrics.request_metrics) {
        if (request.request_id.empty())
            continue;
        if (!authoritative_request_ids.insert(request.request_id).second)
            catalog.duplicate_request_ids.insert(request.request_id);
    }
    for (const auto &selection : metrics.percentile_subjects)
        if (!selection.metric_kind.empty())
            authoritative_metric_ids.insert(selection.metric_kind);
    for (const auto &stage : envelope.stages)
        if (!stage.stage_id.empty())
            authoritative_phase_ids.insert(stage.stage_id);
    for (const auto &phase : metrics.system_metrics.phase_fabric_contributions)
        if (!phase.phase_id.empty())
            authoritative_phase_ids.insert(phase.phase_id);
    for (const auto &operation : envelope.partition_operations) {
        if (!operation.contract.operation_id.empty())
            authoritative_operation_ids.insert(operation.contract.operation_id);
        if (!operation.contract.fragment_id.empty())
            authoritative_fragment_ids.insert(operation.contract.fragment_id);
        const auto call_it = operation.attributes.find("model_execution_call_id");
        if (call_it != operation.attributes.end() && !call_it->second.empty())
            authoritative_call_ids.insert(call_it->second);
    }
    for (const auto &entry : validation.error_budget)
        if (!entry.metric_id.empty())
            authoritative_metric_ids.insert(entry.metric_id);
    for (const auto &check : validation.checks)
        if (!check.check_id.empty())
            authoritative_check_ids.insert(check.check_id);
    std::set<std::string> seen_validation_check_ids;
    for (const auto &check : validation.checks) {
        if (!check.check_id.empty() && !seen_validation_check_ids.insert(check.check_id).second)
            catalog.duplicate_validation_check_ids.insert(check.check_id);
    }
    const auto mark_unresolved_subject = [&](const Core::StructuredSubjectRef &subject) {
        const auto mark = [&catalog](const std::string &kind, const std::string &id) {
            if (!id.empty())
                catalog.unresolved_subject_references.insert(catalog_node_key(kind, id));
        };
        if (!subject.request_id.empty() &&
            authoritative_request_ids.find(subject.request_id) == authoritative_request_ids.end())
            mark("request", subject.request_id);
        if (!subject.phase_id.empty() &&
            authoritative_phase_ids.find(subject.phase_id) == authoritative_phase_ids.end())
            mark("phase", subject.phase_id);
        const auto validate_id = [&](const std::set<std::string> &ids, const char *kind) {
            if (!subject.id.empty() && subject.kind == kind && ids.find(subject.id) == ids.end())
                mark(kind, subject.id);
        };
        validate_id(authoritative_request_ids, "request");
        validate_id(authoritative_metric_ids, "metric");
        validate_id(authoritative_phase_ids, "phase");
        validate_id(authoritative_phase_ids, "stage");
        validate_id(authoritative_phase_ids, "fabric_phase");
        validate_id(authoritative_call_ids, "model_execution_call");
        validate_id(authoritative_fragment_ids, "execution_fragment");
        validate_id(authoritative_operation_ids, "resource_operation");
        validate_id(authoritative_check_ids, "validation_check");
        if (!subject.check_id.empty() &&
            authoritative_check_ids.find(subject.check_id) == authoritative_check_ids.end())
            mark("validation_check", subject.check_id);
    };
    const auto mark_unresolved_evidence = [&](const Core::StructuredEvidenceRef &evidence) {
        mark_unresolved_subject(evidence.subject);
    };
    for (const auto &request : metrics.request_metrics)
        if (!request.request_id.empty())
            catalog.request_ids.insert(request.request_id);
    for (const auto &selection : metrics.percentile_subjects) {
        if (!selection.selected_request_id.empty())
            catalog.request_ids.insert(selection.selected_request_id);
        for (const auto &request_id : selection.member_request_ids)
            if (!request_id.empty())
                catalog.request_ids.insert(request_id);
        for (const auto &subject : selection.subject_refs)
            add_subject_to_catalog(catalog, subject);
    }
    for (const auto &stage : envelope.stages) {
        add_stage_to_catalog(catalog, stage);
        for (const auto &subject : stage.subject_refs)
            if (subject.kind != "fabric_phase" && !subject.phase_id.empty() &&
                subject.phase_id != stage.stage_id)
                catalog.conflicting_subject_phase_references.insert(
                    catalog_node_key(stage.stage_id, subject.phase_id));
        for (const auto &evidence : stage.evidence_refs)
            if (evidence.subject.kind != "fabric_phase" && !evidence.subject.phase_id.empty() &&
                evidence.subject.phase_id != stage.stage_id)
                catalog.conflicting_subject_phase_references.insert(
                    catalog_node_key(stage.stage_id, evidence.subject.phase_id));
    }
    for (const auto &evidence : envelope.evidence_refs)
        add_evidence_ref_to_catalog(catalog, evidence);
    std::map<std::string, std::string> operation_identities;
    for (const auto &operation : envelope.partition_operations) {
        if (!operation.contract.operation_id.empty()) {
            catalog.resource_operation_ids.insert(operation.contract.operation_id);
            const auto [kind_it, inserted] = catalog.resource_operation_kinds.emplace(
                operation.contract.operation_id, operation.contract.resource_kind);
            if (!inserted && kind_it->second != operation.contract.resource_kind)
                catalog.conflicting_resource_operation_ids.insert(operation.contract.operation_id);
            std::ostringstream identity;
            append_canonical_field(identity, operation.contract.resource_kind);
            append_canonical_field(identity, operation.contract.fragment_id);
            const auto request_it = operation.attributes.find("request_id");
            append_canonical_field(identity, request_it == operation.attributes.end()
                                                 ? std::string{}
                                                 : request_it->second);
            const auto call_it = operation.attributes.find("model_execution_call_id");
            append_canonical_field(
                identity, call_it == operation.attributes.end() ? std::string{} : call_it->second);
            const bool identity_inserted =
                operation_identities.emplace(operation.contract.operation_id, identity.str())
                    .second;
            if (!identity_inserted)
                catalog.conflicting_operation_identity_ids.insert(operation.contract.operation_id);
        }
        if (!operation.contract.fragment_id.empty()) {
            catalog.execution_fragment_ids.insert(operation.contract.fragment_id);
        }
        if (!operation.contract.operation_id.empty() && !operation.contract.fragment_id.empty())
            add_catalog_relationship(
                catalog, catalog_node_key("resource_operation", operation.contract.operation_id),
                catalog_node_key("execution_fragment", operation.contract.fragment_id));
        if (!operation.contract.operation_id.empty()) {
            const auto request_it = operation.attributes.find("request_id");
            if (request_it != operation.attributes.end() && !request_it->second.empty())
                add_catalog_relationship(
                    catalog,
                    catalog_node_key("resource_operation", operation.contract.operation_id),
                    catalog_node_key("request", request_it->second));
        }
        if (!operation.contract.fragment_id.empty()) {
            const auto call_it = operation.attributes.find("model_execution_call_id");
            if (call_it != operation.attributes.end() && !call_it->second.empty())
                add_catalog_relationship(
                    catalog, catalog_node_key("execution_fragment", operation.contract.fragment_id),
                    catalog_node_key("model_execution_call", call_it->second));
        }
    }
    for (const auto &operation : envelope.partition_operations) {
        const auto request_it = operation.attributes.find("request_id");
        if (request_it != operation.attributes.end() && !request_it->second.empty() &&
            authoritative_request_ids.find(request_it->second) == authoritative_request_ids.end())
            catalog.unresolved_subject_references.insert(
                catalog_node_key("request", request_it->second));
    }
    for (const auto &check : validation.checks) {
        if (check.status != "pass")
            continue;
        if (!check.check_id.empty()) {
            catalog.validation_check_ids.insert(check.check_id);
        }
        for (const auto &subject : check.subject_refs)
            add_subject_to_catalog(catalog, subject);
        for (const auto &evidence : check.evidence_refs)
            add_evidence_ref_to_catalog(catalog, evidence);
        if (!check.check_id.empty()) {
            const std::string check_node = catalog_node_key("validation_check", check.check_id);
            for (const auto &subject : check.subject_refs) {
                if (!subject.id.empty())
                    add_catalog_relationship(catalog, check_node,
                                             catalog_node_key(subject.kind, subject.id));
                if (!subject.request_id.empty())
                    add_catalog_relationship(catalog, check_node,
                                             catalog_node_key("request", subject.request_id));
            }
        }
    }
    for (const auto &entry : validation.error_budget)
        if (!entry.metric_id.empty())
            catalog.metric_ids.insert(entry.metric_id);
    if (tail != nullptr) {
        for (const auto &link : tail->cause_chain) {
            for (const auto &subject : link.subject_refs)
                add_subject_to_catalog(catalog, subject);
            for (const auto &evidence : link.evidence_refs)
                add_evidence_ref_to_catalog(catalog, evidence);
        }
        for (const auto &entry : tail->attribution_ranking) {
            for (const auto &subject : entry.subject_refs)
                add_subject_to_catalog(catalog, subject);
            for (const auto &evidence : entry.evidence_refs)
                add_evidence_ref_to_catalog(catalog, evidence);
        }
    }
    for (const auto &selection : metrics.percentile_subjects)
        for (const auto &subject : selection.subject_refs)
            mark_unresolved_subject(subject);
    for (const auto &domain : metrics.system_metrics.fabric_domain_utilization)
        for (const auto &subject : domain.subject_refs)
            mark_unresolved_subject(subject);
    for (const auto &stage : envelope.stages) {
        for (const auto &subject : stage.subject_refs)
            mark_unresolved_subject(subject);
        for (const auto &evidence : stage.evidence_refs)
            mark_unresolved_evidence(evidence);
    }
    for (const auto &evidence : envelope.evidence_refs)
        mark_unresolved_evidence(evidence);
    for (const auto &check : validation.checks) {
        for (const auto &subject : check.subject_refs)
            mark_unresolved_subject(subject);
        for (const auto &evidence : check.evidence_refs)
            mark_unresolved_evidence(evidence);
    }
    if (tail != nullptr) {
        for (const auto &link : tail->cause_chain) {
            for (const auto &subject : link.subject_refs)
                mark_unresolved_subject(subject);
            for (const auto &evidence : link.evidence_refs)
                mark_unresolved_evidence(evidence);
        }
        for (const auto &entry : tail->attribution_ranking) {
            for (const auto &subject : entry.subject_refs)
                mark_unresolved_subject(subject);
            for (const auto &evidence : entry.evidence_refs)
                mark_unresolved_evidence(evidence);
        }
    }
    return catalog;
}

Core::ContractResult validate_evidence_object_catalog(const EvidenceObjectCatalog &objects,
                                                      const Core::MetricsReport &metrics,
                                                      const Core::TailCauseChainReport *tail,
                                                      const Core::S7ExecutionEnvelope &envelope,
                                                      const Core::ValidationReport &validation) {
    for (std::size_t index = 0; index < metrics.request_metrics.size(); ++index) {
        if (metrics.request_metrics[index].request_id.empty()) {
            std::vector<ContractError> errors;
            add_error(errors, "CA1_OBJECT_CATALOG_REQUEST_ID_MISSING",
                      "metrics report request records must declare a nonempty request_id",
                      "/metrics/request_metrics/" + std::to_string(index) + "/request_id");
            return from_errors(std::move(errors));
        }
    }
    const EvidenceObjectCatalog expected =
        build_evidence_object_catalog(metrics, tail, envelope, validation);
    if (!expected.conflicting_resource_operation_ids.empty()) {
        std::vector<ContractError> errors;
        add_error(errors, "CA1_OBJECT_CATALOG_RESOURCE_KIND_CONFLICT",
                  "run-bound operation_id has conflicting resource_kind values",
                  "/execution_envelope/partition_operations");
        return from_errors(std::move(errors));
    }
    if (!expected.conflicting_operation_identity_ids.empty()) {
        std::vector<ContractError> errors;
        add_error(errors, "CA1_OBJECT_CATALOG_OPERATION_ID_CONFLICT",
                  "run-bound operation_id is reused with conflicting fragment or request identity",
                  "/execution_envelope/partition_operations");
        return from_errors(std::move(errors));
    }
    if (!expected.unresolved_subject_references.empty()) {
        std::vector<ContractError> errors;
        add_error(errors, "CA1_OBJECT_CATALOG_SUBJECT_REFERENCE_UNRESOLVED",
                  "run-bound subject reference does not resolve to an authoritative report object",
                  "/execution_envelope/subject_refs");
        return from_errors(std::move(errors));
    }
    if (!expected.conflicting_subject_phase_references.empty()) {
        std::vector<ContractError> errors;
        add_error(errors, "CA1_OBJECT_CATALOG_SUBJECT_PHASE_CONFLICT",
                  "stage subject phase_id must match its containing stage",
                  "/execution_envelope/stages/subject_refs");
        return from_errors(std::move(errors));
    }
    if (!expected.duplicate_request_ids.empty()) {
        std::vector<ContractError> errors;
        add_error(errors, "CA1_OBJECT_CATALOG_REQUEST_ID_CONFLICT",
                  "metrics report must not repeat request_id with conflicting records",
                  "/metrics/request_metrics");
        return from_errors(std::move(errors));
    }
    if (!expected.duplicate_validation_check_ids.empty()) {
        std::vector<ContractError> errors;
        add_error(errors, "CA1_OBJECT_CATALOG_VALIDATION_CHECK_ID_CONFLICT",
                  "validation report must not repeat check_id with conflicting records",
                  "/validation/checks");
        return from_errors(std::move(errors));
    }
    if (same_object_catalog(objects, expected))
        return Core::contract_success();
    std::vector<ContractError> errors;
    add_error(errors, "CA1_OBJECT_CATALOG_RUN_BOUND_MISMATCH",
              "object catalog must exactly match IDs derived from run-bound artifacts", "/objects");
    return from_errors(std::move(errors));
}

ClaimScopeDecision resolve_claim_scope(const RunManifest &manifest,
                                       const std::vector<CalibrationAssetRecord> &assets,
                                       const bool calibration_workflow_passed,
                                       const bool independent_held_out_validation) {
    ClaimScopeDecision decision;
    decision.requested_scope = manifest.requested_claim_scope;
    if (decision.requested_scope.empty())
        decision.requested_scope = Core::to_string(manifest.provenance.allowed_claim_scope);
    const bool all_real_authenticated =
        !assets.empty() && std::all_of(assets.begin(), assets.end(), [](const auto &asset) {
            return asset.source_mode == Core::TraceSourceMode::RealTrace &&
                   trusted_real_attestation_available(asset);
        });
    const bool has_calibration_asset =
        std::any_of(assets.begin(), assets.end(), [](const auto &asset) {
            return asset.purpose == CalibrationAssetPurpose::Calibration;
        });
    const bool has_held_out_asset =
        std::any_of(assets.begin(), assets.end(), [](const auto &asset) {
            return asset.purpose == CalibrationAssetPurpose::HeldOutValidation;
        });
    if (manifest.provenance.source_mode == Core::TraceSourceMode::SyntheticTrace) {
        decision.effective_scope = kClaimSyntheticConsistency;
        decision.reasons.push_back(
            "synthetic_trace_only_supports_structural_and_determinism_checks");
    } else if (manifest.provenance.source_mode ==
               Core::TraceSourceMode::CompatibilityHarnessTrace) {
        decision.effective_scope = kClaimCompatibilityCrossCheck;
        decision.reasons.push_back("compatibility_harness_trace_is_not_hardware_calibration");
    } else if (manifest.provenance.source_mode == Core::TraceSourceMode::RealTrace &&
               all_real_authenticated && has_calibration_asset && has_held_out_asset &&
               calibration_workflow_passed && independent_held_out_validation) {
        decision.effective_scope = kClaimHeldOutValidation;
    } else if (manifest.provenance.source_mode == Core::TraceSourceMode::RealTrace &&
               all_real_authenticated && has_calibration_asset && calibration_workflow_passed) {
        decision.effective_scope = kClaimCalibratedPrediction;
    } else {
        decision.effective_scope = kClaimAwaitingCalibration;
        decision.reasons.push_back(
            "awaiting_authenticated_real_calibration_and_independent_validation");
    }

    int maximum_declared_rank =
        claim_rank(Core::to_string(manifest.provenance.allowed_claim_scope));
    for (const auto &asset : assets)
        maximum_declared_rank =
            std::min(maximum_declared_rank, claim_rank(asset.allowed_claim_scope));
    const int effective_rank = claim_rank(decision.effective_scope);
    if (maximum_declared_rank < 0) {
        decision.effective_scope = kClaimAwaitingCalibration;
        decision.reasons.push_back("effective_scope_capped_by_declared_provenance");
    } else if (effective_rank > maximum_declared_rank) {
        decision.effective_scope = claim_for_rank(maximum_declared_rank);
        decision.reasons.push_back("effective_scope_capped_by_declared_provenance");
    }
    decision.downgraded =
        claim_rank(decision.requested_scope) > claim_rank(decision.effective_scope) ||
        decision.requested_scope != decision.effective_scope;
    return decision;
}

CalibrationEvidenceValidationResult
validate_calibration_evidence_impl(const CalibrationEvidenceBundle &bundle,
                                   const bool run_bound_catalog_verified) {
    CalibrationEvidenceValidationResult output;
    std::vector<ContractError> errors;
    if (bundle.schema_version != kCalibrationEvidenceSchemaVersion)
        add_error(errors, "CA1_EVIDENCE_SCHEMA_UNSUPPORTED", "unsupported evidence bundle schema",
                  "/schema_version");
    const ContractResult run_result = validate_run_manifest(bundle.run_manifest);
    errors.insert(errors.end(), run_result.errors.begin(), run_result.errors.end());
    const ContractResult asset_result = validate_calibration_asset_records(bundle.assets);
    errors.insert(errors.end(), asset_result.errors.begin(), asset_result.errors.end());
    for (std::size_t index = 0; index < bundle.assets.size(); ++index) {
        const CalibrationAssetRecord &asset = bundle.assets[index];
        if (asset.source_mode != Core::TraceSourceMode::RealTrace)
            continue;
        const ContractResult file_result = validate_calibration_asset_records({asset}, true);
        for (const auto &error : file_result.errors) {
            if (error.code == "CA1_ASSET_SHA256_MISMATCH")
                errors.push_back({error.category, error.code, error.message,
                                  "/assets/" + std::to_string(index) + "/" +
                                      error.field_path.substr(std::string("/assets/0/").size()),
                                  error.retriable});
        }
    }
    for (std::size_t index = 0; index < bundle.assets.size(); ++index) {
        const CalibrationAssetRecord &asset = bundle.assets[index];
        const std::string path = "/assets/" + std::to_string(index);
        if (asset.source_id != bundle.run_manifest.provenance.source_id)
            add_error(errors, "CA1_ASSET_SOURCE_ID_MISMATCH",
                      "calibration asset source_id must match the run provenance source_id",
                      path + "/source_id");
        if (asset.source_mode != bundle.run_manifest.provenance.source_mode)
            add_error(errors, "CA1_ASSET_SOURCE_MODE_MISMATCH",
                      "calibration asset source mode must match the run provenance source mode",
                      path + "/source_mode");
        if (asset.model_id != bundle.run_manifest.model_id)
            add_error(errors, "CA1_ASSET_MODEL_MISMATCH",
                      "calibration asset model must match the run manifest model",
                      path + "/model_id");
        if (asset.model_version != bundle.run_manifest.model_version)
            add_error(errors, "CA1_ASSET_MODEL_VERSION_MISMATCH",
                      "calibration asset model version must match the run manifest model version",
                      path + "/model_version");
        if (asset.engine != bundle.run_manifest.engine_semantic_version)
            add_error(errors, "CA1_ASSET_ENGINE_MISMATCH",
                      "calibration asset engine must match the run semantic profile version",
                      path + "/engine");
        if (asset.topology != bundle.run_manifest.topology)
            add_error(errors, "CA1_ASSET_TOPOLOGY_MISMATCH",
                      "calibration asset topology must match the run manifest topology",
                      path + "/topology");
        if (asset.hardware_environment != bundle.run_manifest.gpu_model)
            add_error(errors, "CA1_ASSET_HARDWARE_MISMATCH",
                      "calibration asset hardware must match the run manifest hardware",
                      path + "/hardware_environment");
    }
    output.claim_scope =
        resolve_claim_scope(bundle.run_manifest, bundle.assets, bundle.calibration_workflow_passed,
                            bundle.independent_held_out_validation);
    if (bundle.assets.empty() && bundle.artifacts.empty() && bundle.evidence_links.empty() &&
        object_catalog_empty(bundle.objects))
        add_error(errors, "CA1_EVIDENCE_EMPTY",
                  "evidence bundle must contain at least one evidence-bearing record", "/evidence");
    const bool has_available_artifact =
        std::any_of(bundle.artifacts.begin(), bundle.artifacts.end(),
                    [](const EvidenceArtifactIdentity &artifact) { return artifact.available; });
    const bool has_resolvable_consistency_chain =
        has_available_artifact && !bundle.evidence_links.empty() &&
        !bundle.objects.metric_ids.empty() && !bundle.objects.validation_check_ids.empty();
    if ((output.claim_scope.effective_scope == kClaimSyntheticConsistency ||
         output.claim_scope.effective_scope == kClaimCompatibilityCrossCheck) &&
        !has_resolvable_consistency_chain)
        add_error(errors, "CA1_CONSISTENCY_CHECK_MISSING",
                  "non-real consistency claims require an available result artifact and a "
                  "resolvable validation chain",
                  "/evidence");
    if ((!bundle.evidence_links.empty() || !object_catalog_empty(bundle.objects)) &&
        !run_bound_catalog_verified)
        add_error(errors, "CA1_OBJECT_CATALOG_UNVERIFIED",
                  "object catalog must be verified by a run-bound adapter before use",
                  "/object_catalog_verified");
    if (!output.claim_scope.requested_scope.empty() &&
        claim_rank(output.claim_scope.requested_scope) < 0)
        add_error(errors, "CA1_EVIDENCE_REQUESTED_SCOPE_INVALID",
                  "bundle requested claim scope is not recognized",
                  "/run_manifest/requested_claim_scope");
    std::set<std::string> artifact_ids;
    for (std::size_t index = 0; index < bundle.artifacts.size(); ++index) {
        validate_artifact_identity(bundle.run_manifest, bundle.artifacts[index], errors,
                                   "/artifacts/" + std::to_string(index));
        if (!artifact_ids.insert(bundle.artifacts[index].artifact_id).second)
            add_error(errors, "CA1_ARTIFACT_ID_DUPLICATE", "artifact IDs must be unique",
                      "/artifacts/" + std::to_string(index) + "/artifact_id");
        if (bundle.artifacts[index].available && claim_rank(bundle.artifacts[index].claim_scope) >
                                                     claim_rank(output.claim_scope.effective_scope))
            add_error(errors, "CA1_ARTIFACT_CLAIM_SCOPE_EXCEEDS_EVIDENCE",
                      "artifact claim scope exceeds the evidence-supported scope",
                      "/artifacts/" + std::to_string(index) + "/claim_scope");
        const std::string required_source_scope =
            exact_source_claim(bundle.artifacts[index].provenance.source_mode);
        if (bundle.artifacts[index].available && !required_source_scope.empty() &&
            bundle.artifacts[index].claim_scope != required_source_scope)
            add_error(errors, "CA1_ARTIFACT_SOURCE_CLAIM_SCOPE_MISMATCH",
                      "non-real artifacts must use the exact source-specific evidence scope",
                      "/artifacts/" + std::to_string(index) + "/claim_scope");
    }
    std::set<std::string> link_ids;
    std::set<std::string> asset_ids;
    for (const auto &asset : bundle.assets)
        asset_ids.insert(asset.asset_id);
    for (std::size_t index = 0; index < bundle.evidence_links.size(); ++index) {
        const EvidenceChainLink &link = bundle.evidence_links[index];
        const std::string path = "/evidence_links/" + std::to_string(index);
        if (link.link_id.empty() || !link_ids.insert(link.link_id).second)
            add_error(errors, "CA1_EVIDENCE_LINK_ID_DUPLICATE", "evidence link IDs must be unique",
                      path + "/link_id");
        const std::pair<const std::string *, const char *> required[] = {
            {&link.metric_id, "metric_id"},
            {&link.request_id, "request_id"},
            {&link.phase_id, "phase_id"},
            {&link.model_execution_call_id, "model_execution_call_id"},
            {&link.execution_fragment_id, "execution_fragment_id"},
            {&link.resource_operation_id, "resource_operation_id"},
            {&link.resource_kind, "resource_kind"},
            {&link.model_parameter_id, "model_parameter_id"},
            {&link.calibration_asset_id, "calibration_asset_id"},
            {&link.validation_check_id, "validation_check_id"},
            {&link.computation, "computation"},
        };
        for (const auto &field : required) {
            if (field.first->empty())
                add_error(errors, "CA1_EVIDENCE_LINK_FIELD_MISSING",
                          "evidence links require every lineage field", path + "/" + field.second);
        }
        const std::pair<const std::string *, const std::set<std::string> *> refs[] = {
            {&link.metric_id, &bundle.objects.metric_ids},
            {&link.request_id, &bundle.objects.request_ids},
            {&link.phase_id, &bundle.objects.phase_ids},
            {&link.model_execution_call_id, &bundle.objects.model_execution_call_ids},
            {&link.execution_fragment_id, &bundle.objects.execution_fragment_ids},
            {&link.resource_operation_id, &bundle.objects.resource_operation_ids},
            {&link.model_parameter_id, &bundle.objects.model_parameter_ids},
            {&link.validation_check_id, &bundle.objects.validation_check_ids},
        };
        for (const auto &ref : refs) {
            if (!ref.first->empty() && ref.second->find(*ref.first) == ref.second->end())
                add_error(errors, "CA1_EVIDENCE_REFERENCE_UNRESOLVED",
                          "evidence link references an object absent from the verified catalog",
                          path);
        }
        if (!link.resource_operation_id.empty()) {
            const auto kind_it =
                bundle.objects.resource_operation_kinds.find(link.resource_operation_id);
            if (kind_it == bundle.objects.resource_operation_kinds.end() ||
                kind_it->second != link.resource_kind)
                add_error(errors, "CA1_EVIDENCE_RESOURCE_KIND_MISMATCH",
                          "evidence link resource_kind must match the run-bound resource operation",
                          path + "/resource_kind");
        }
        if (run_bound_catalog_verified && !link.metric_id.empty() && !link.request_id.empty() &&
            !link.phase_id.empty() && !link.model_execution_call_id.empty() &&
            !link.execution_fragment_id.empty() && !link.resource_operation_id.empty() &&
            !link.model_parameter_id.empty() && !link.validation_check_id.empty() &&
            !link_nodes_connected(bundle.objects, link))
            add_error(errors, "CA1_EVIDENCE_RELATIONSHIP_UNPROVEN",
                      "evidence link object IDs are not connected by run-bound relationships",
                      path);
        if (!link.calibration_asset_id.empty() &&
            asset_ids.find(link.calibration_asset_id) == asset_ids.end())
            add_error(errors, "CA1_EVIDENCE_ASSET_REFERENCE_UNRESOLVED",
                      "evidence link references an unknown calibration asset",
                      path + "/calibration_asset_id");
    }
    if (!bundle.artifacts.empty() && bundle.evidence_links.empty())
        add_error(errors, "CA1_EVIDENCE_LINKS_EMPTY",
                  "available report artifacts require structured evidence links",
                  "/evidence_links");
    output.result = from_errors(std::move(errors));
    if (!output.result.succeeded()) {
        output.claim_scope.effective_scope = kClaimAwaitingCalibration;
        output.claim_scope.downgraded = true;
        output.claim_scope.reasons.push_back("evidence_validation_failed_scope_downgraded");
    }
    output.run_identity = run_manifest_identity(bundle.run_manifest);
    output.report_identity = evidence_report_identity(bundle, output.claim_scope);
    return output;
}

CalibrationEvidenceValidationResult
validate_calibration_evidence(const CalibrationEvidenceBundle &bundle) {
    return validate_calibration_evidence_impl(bundle, false);
}

CalibrationEvidenceValidationResult validate_calibration_evidence(
    const CalibrationEvidenceBundle &bundle, const Core::MetricsReport &metrics,
    const Core::TailCauseChainReport *tail, const Core::S7ExecutionEnvelope &envelope,
    const Core::ValidationReport &validation) {
    const ContractResult run_result =
        validate_run_bound_artifacts(bundle.run_manifest, metrics, tail, envelope, validation);
    const ContractResult catalog_result =
        validate_evidence_object_catalog(bundle.objects, metrics, tail, envelope, validation);
    const ContractResult content_result =
        validate_run_bound_artifact_content(bundle, metrics, tail, envelope, validation);
    const ContractResult evidence_reference_result =
        validate_run_bound_evidence_references(bundle, metrics, tail, envelope, validation);
    const bool trusted_catalog = run_result.succeeded() && catalog_result.succeeded() &&
                                 evidence_reference_result.succeeded();
    CalibrationEvidenceValidationResult output =
        validate_calibration_evidence_impl(bundle, trusted_catalog);
    output.result.errors.insert(output.result.errors.end(), run_result.errors.begin(),
                                run_result.errors.end());
    output.result.errors.insert(output.result.errors.end(), catalog_result.errors.begin(),
                                catalog_result.errors.end());
    output.result.errors.insert(output.result.errors.end(), content_result.errors.begin(),
                                content_result.errors.end());
    output.result.errors.insert(output.result.errors.end(),
                                evidence_reference_result.errors.begin(),
                                evidence_reference_result.errors.end());
    for (std::size_t index = 0; index < bundle.evidence_links.size(); ++index) {
        const auto check_it = std::find_if(
            validation.checks.begin(), validation.checks.end(),
            [&bundle, index](const Core::ValidationCheck &check) {
                return check.check_id == bundle.evidence_links[index].validation_check_id;
            });
        if (check_it != validation.checks.end() && check_it->status != "pass")
            add_error(output.result.errors, "CA1_EVIDENCE_CHECK_NOT_PASSED",
                      "evidence links may reference only passing validation checks",
                      "/evidence_links/" + std::to_string(index) + "/validation_check_id");
    }
    if (!output.result.errors.empty()) {
        output.result.status = Core::ResultStatus::Failed;
        output.claim_scope.effective_scope = kClaimAwaitingCalibration;
        output.claim_scope.downgraded = true;
        const std::string reason = "evidence_validation_failed_scope_downgraded";
        if (std::find(output.claim_scope.reasons.begin(), output.claim_scope.reasons.end(),
                      reason) == output.claim_scope.reasons.end())
            output.claim_scope.reasons.push_back(reason);
        output.report_identity = evidence_report_identity(bundle, output.claim_scope);
    }
    return output;
}

Core::ContractResult validate_run_bound_artifacts(const RunManifest &manifest,
                                                  const Core::MetricsReport &metrics,
                                                  const Core::TailCauseChainReport *tail,
                                                  const Core::S7ExecutionEnvelope &envelope,
                                                  const Core::ValidationReport &validation) {
    std::vector<ContractError> errors;
    const ContractResult run_result = validate_run_manifest(manifest);
    errors.insert(errors.end(), run_result.errors.begin(), run_result.errors.end());
    if (metrics.schema_version != "tilesim.metrics_report.v1")
        add_error(errors, "CA1_REPORT_SCHEMA_UNSUPPORTED", "metrics report schema is unsupported",
                  "/metrics/schema_version");
    if (envelope.schema_version != Core::kS7ExecutionEnvelopeSchemaVersion)
        add_error(errors, "CA1_REPORT_SCHEMA_UNSUPPORTED",
                  "execution envelope schema is unsupported", "/execution_envelope/schema_version");
    if (validation.schema_version != Core::kValidationReportSchemaVersion)
        add_error(errors, "CA1_REPORT_SCHEMA_UNSUPPORTED",
                  "validation report schema is unsupported", "/validation/schema_version");
    if (tail != nullptr && tail->schema_version != Core::kTailCauseChainReportSchemaVersion)
        add_error(errors, "CA1_REPORT_SCHEMA_UNSUPPORTED",
                  "tail attribution report schema is unsupported", "/tail/schema_version");
    if (metrics.run_id != manifest.run_id || validation.run_id != manifest.run_id ||
        envelope.run_id != manifest.run_id || (tail != nullptr && tail->run_id != manifest.run_id))
        add_error(errors, "CA1_REPORT_RUN_ID_MISMATCH",
                  "reports and execution envelope must share run_id", "/reports/run_id");
    if (!same_provenance(metrics.trace_provenance, manifest.provenance) ||
        !same_provenance(validation.trace_provenance, manifest.provenance) ||
        !same_provenance(envelope.trace_provenance, manifest.provenance) ||
        (tail != nullptr && !same_provenance(tail->trace_provenance, manifest.provenance)))
        add_error(errors, "CA1_REPORT_PROVENANCE_MISMATCH",
                  "reports and execution envelope must share the run provenance tuple",
                  "/reports/provenance");
    if (envelope.trace_package_id != manifest.package_id ||
        envelope.trace_package_experiment_id != manifest.experiment_id ||
        envelope.trace_package_physical_run_id != manifest.physical_run_id)
        add_error(errors, "CA1_REPORT_PACKAGE_ID_MISMATCH",
                  "execution envelope package identity must match the run manifest",
                  "/execution_envelope/trace_package_id");
    return from_errors(std::move(errors));
}

std::string canonical_run_manifest(const RunManifest &manifest) {
    std::ostringstream out;
    append_canonical_field(out, manifest.schema_version);
    append_canonical_field(out, manifest.run_id);
    append_canonical_field(out, manifest.git_commit);
    append_canonical_field(out, manifest.engine_type);
    append_canonical_field(out, manifest.engine_semantic_version);
    append_canonical_field(out, manifest.model_id);
    append_canonical_field(out, manifest.model_version);
    append_canonical_field(out, manifest.package_id);
    append_canonical_field(out, manifest.experiment_id);
    append_canonical_field(out, manifest.physical_run_id);
    append_canonical_field(out, manifest.trace_sha256);
    append_canonical_field(out, manifest.topology_sha256);
    append_canonical_field(out, manifest.parameter_sha256);
    append_canonical_field(out, manifest.configuration_sha256);
    append_canonical_field(out, manifest.gpu_model);
    append_canonical_field(out, manifest.driver_version);
    append_canonical_field(out, manifest.cuda_version);
    append_canonical_field(out, manifest.communication_library);
    append_canonical_field(out, manifest.topology);
    append_canonical_field(out, std::to_string(static_cast<int>(manifest.gpu_participation_mode)));
    append_canonical_field(out, std::to_string(static_cast<int>(manifest.fidelity_tier)));
    append_canonical_field(out, manifest.fidelity_policy);
    append_canonical_field(out, map_canonical(manifest.timing_boundaries));
    append_canonical_uint64(out, manifest.warmup_count);
    append_canonical_field(out, manifest.synchronization);
    append_canonical_field(out, manifest.capture_window);
    append_canonical_uint64(out, manifest.event_loss_count);
    append_canonical_field(out, number(manifest.instrumentation_overhead));
    append_canonical_field(out, manifest.started_at);
    append_canonical_field(out, manifest.finished_at);
    append_canonical_field(out, provenance_canonical(manifest.provenance));
    append_canonical_field(out, manifest.requested_claim_scope);
    append_canonical_field(out, vector_canonical(manifest.participating_run_ids));
    return out.str();
}

std::string run_manifest_identity(const RunManifest &manifest) {
    return sha256_content(canonical_run_manifest(manifest));
}

std::string evidence_report_identity(const CalibrationEvidenceBundle &bundle,
                                     const ClaimScopeDecision &claim_scope) {
    std::vector<std::string> artifacts;
    for (const auto &artifact : bundle.artifacts)
        artifacts.push_back(artifact_canonical(artifact));
    std::vector<std::string> assets;
    for (const auto &asset : bundle.assets)
        assets.push_back(asset_canonical(asset));
    std::vector<std::string> links;
    for (const auto &link : bundle.evidence_links)
        links.push_back(evidence_link_canonical(link));
    std::sort(assets.begin(), assets.end());
    std::sort(artifacts.begin(), artifacts.end());
    std::sort(links.begin(), links.end());
    std::ostringstream canonical;
    append_canonical_field(canonical, bundle.schema_version);
    append_canonical_field(canonical, run_manifest_identity(bundle.run_manifest));
    append_canonical_field(canonical, claim_scope.requested_scope);
    append_canonical_field(canonical, claim_scope.effective_scope);
    append_canonical_bool(canonical, claim_scope.downgraded);
    append_canonical_field(canonical, vector_canonical(claim_scope.reasons));
    append_canonical_field(canonical, vector_canonical(assets));
    append_canonical_field(canonical, vector_canonical(artifacts));
    append_canonical_field(canonical, object_catalog_canonical(bundle.objects));
    append_canonical_bool(canonical, bundle.object_catalog_verified);
    append_canonical_field(canonical, vector_canonical(links));
    append_canonical_bool(canonical, bundle.calibration_workflow_passed);
    append_canonical_bool(canonical, bundle.independent_held_out_validation);
    return sha256_content(canonical.str());
}

std::string to_json(const RunManifest &manifest) {
    std::ostringstream out;
    out << "{\"schema_version\":" << quote(manifest.schema_version)
        << ",\"run_id\":" << quote(manifest.run_id)
        << ",\"git_commit\":" << quote(manifest.git_commit)
        << ",\"engine_type\":" << quote(manifest.engine_type)
        << ",\"engine_semantic_version\":" << quote(manifest.engine_semantic_version)
        << ",\"model_id\":" << quote(manifest.model_id)
        << ",\"model_version\":" << quote(manifest.model_version)
        << ",\"package_id\":" << quote(manifest.package_id)
        << ",\"experiment_id\":" << quote(manifest.experiment_id)
        << ",\"physical_run_id\":" << quote(manifest.physical_run_id)
        << ",\"trace_sha256\":" << quote(manifest.trace_sha256)
        << ",\"topology_sha256\":" << quote(manifest.topology_sha256)
        << ",\"parameter_sha256\":" << quote(manifest.parameter_sha256)
        << ",\"configuration_sha256\":" << quote(manifest.configuration_sha256)
        << ",\"gpu_model\":" << quote(manifest.gpu_model)
        << ",\"driver_version\":" << quote(manifest.driver_version)
        << ",\"cuda_version\":" << quote(manifest.cuda_version)
        << ",\"communication_library\":" << quote(manifest.communication_library)
        << ",\"topology\":" << quote(manifest.topology)
        << ",\"gpu_participation_mode\":" << quote(Core::to_string(manifest.gpu_participation_mode))
        << ",\"fidelity_tier\":" << quote(Core::to_string(manifest.fidelity_tier))
        << ",\"fidelity_policy\":" << quote(manifest.fidelity_policy) << ",\"timing_boundaries\":{";
    bool first_boundary = true;
    for (const auto &boundary : manifest.timing_boundaries) {
        if (!first_boundary)
            out << ',';
        first_boundary = false;
        out << quote(boundary.first) << ':' << quote(boundary.second);
    }
    out << "}"
        << ",\"warmup_count\":" << manifest.warmup_count
        << ",\"synchronization\":" << quote(manifest.synchronization)
        << ",\"capture_window\":" << quote(manifest.capture_window)
        << ",\"event_loss_count\":" << manifest.event_loss_count
        << ",\"instrumentation_overhead\":" << number(manifest.instrumentation_overhead)
        << ",\"started_at\":" << quote(manifest.started_at)
        << ",\"finished_at\":" << quote(manifest.finished_at) << ",\"provenance\":{\"source_mode\":"
        << quote(Core::to_string(manifest.provenance.source_mode)) << ",\"calibration_level\":"
        << quote(Core::to_string(manifest.provenance.calibration_level))
        << ",\"allowed_claim_scope\":"
        << quote(Core::to_string(manifest.provenance.allowed_claim_scope))
        << ",\"source_id\":" << quote(manifest.provenance.source_id)
        << ",\"generation_path\":" << quote(manifest.provenance.generation_path)
        << ",\"capture_or_generation_time\":"
        << quote(manifest.provenance.capture_or_generation_time)
        << ",\"upstream_tooling\":" << quote(manifest.provenance.upstream_tooling)
        << ",\"trace_kind\":" << quote(manifest.provenance.trace_kind) << ",\"notes\":[";
    for (std::size_t i = 0; i < manifest.provenance.notes.size(); ++i) {
        if (i)
            out << ',';
        out << quote(manifest.provenance.notes[i]);
    }
    out << "]}"
        << ",\"participating_run_ids\":[";
    for (std::size_t i = 0; i < manifest.participating_run_ids.size(); ++i) {
        if (i)
            out << ',';
        out << quote(manifest.participating_run_ids[i]);
    }
    out << "]"
        << ",\"run_identity\":" << quote(run_manifest_identity(manifest))
        << ",\"requested_claim_scope\":" << quote(manifest.requested_claim_scope) << "}";
    return out.str();
}

std::string to_json(const CalibrationAssetRecord &asset) {
    std::ostringstream out;
    out << "{\"schema_version\":" << quote(asset.schema_version)
        << ",\"asset_id\":" << quote(asset.asset_id)
        << ",\"content_path\":" << quote(asset.content_path)
        << ",\"sha256\":" << quote(asset.sha256)
        << ",\"source_mode\":" << quote(Core::to_string(asset.source_mode))
        << ",\"source_id\":" << quote(asset.source_id)
        << ",\"subsystem\":" << quote(asset.subsystem)
        << ",\"fit_scope\":" << quote(asset.fit_scope)
        << ",\"generation_or_collection_method\":" << quote(asset.generation_or_collection_method)
        << ",\"tool_version\":" << quote(asset.tool_version)
        << ",\"hardware_environment\":" << quote(asset.hardware_environment)
        << ",\"software_environment\":" << quote(asset.software_environment)
        << ",\"model_id\":" << quote(asset.model_id)
        << ",\"model_version\":" << quote(asset.model_version)
        << ",\"engine\":" << quote(asset.engine) << ",\"topology\":" << quote(asset.topology)
        << ",\"input_unit\":" << quote(asset.input_unit)
        << ",\"observed_unit\":" << quote(asset.observed_unit) << ",\"valid_regime\":{";
    bool first_regime = true;
    for (const auto &entry : asset.valid_regime) {
        if (!first_regime)
            out << ',';
        first_regime = false;
        out << quote(entry.first) << ':' << quote(entry.second);
    }
    out << "}"
        << ",\"warmup_count\":" << asset.warmup_count
        << ",\"synchronization\":" << quote(asset.synchronization)
        << ",\"capture_window\":" << quote(asset.capture_window)
        << ",\"event_loss_count\":" << asset.event_loss_count
        << ",\"instrumentation_overhead\":" << number(asset.instrumentation_overhead)
        << ",\"observed_fields\":[";
    std::size_t field_index = 0;
    for (const auto &field : asset.observed_fields) {
        if (field_index++)
            out << ',';
        out << quote(field);
    }
    out << "],\"inferred_fields\":[";
    field_index = 0;
    for (const auto &field : asset.inferred_fields) {
        if (field_index++)
            out << ',';
        out << quote(field);
    }
    out << "]"
        << ",\"intended_use\":" << quote(asset.intended_use)
        << ",\"purpose\":" << quote(to_string(asset.purpose))
        << ",\"allowed_claim_scope\":" << quote(asset.allowed_claim_scope)
        << ",\"license_spdx\":" << quote(asset.license_spdx)
        << ",\"authenticated_collection\":" << (asset.authenticated_collection ? "true" : "false")
        << ",\"collector_attestation\":" << quote(asset.collector_attestation) << "}";
    return out.str();
}

std::string to_json(const CalibrationEvidenceBundle &bundle) {
    // A bundle-only serializer has no run-bound object context.  Reuse the
    // validating entrypoint so it cannot emit synthetic or real claims for
    // an empty, malformed, or unverified evidence chain.
    const CalibrationEvidenceValidationResult validation = validate_calibration_evidence(bundle);
    const ClaimScopeDecision &decision = validation.claim_scope;
    std::ostringstream out;
    out << "{\"schema_version\":" << quote(bundle.schema_version)
        << ",\"run_manifest\":" << to_json(bundle.run_manifest)
        << ",\"run_identity\":" << quote(run_manifest_identity(bundle.run_manifest))
        << ",\"effective_claim_scope\":" << quote(decision.effective_scope) << ",\"assets\":[";
    for (std::size_t i = 0; i < bundle.assets.size(); ++i) {
        if (i)
            out << ',';
        out << to_json(bundle.assets[i]);
    }
    out << "],\"artifacts\":[";
    for (std::size_t i = 0; i < bundle.artifacts.size(); ++i) {
        if (i)
            out << ',';
        const auto &artifact = bundle.artifacts[i];
        out << "{\"artifact_id\":" << quote(artifact.artifact_id)
            << ",\"artifact_kind\":" << quote(artifact.artifact_kind)
            << ",\"schema_revision\":" << quote(artifact.schema_revision)
            << ",\"content_sha256\":" << quote(artifact.content_sha256)
            << ",\"run_id\":" << quote(artifact.run_id)
            << ",\"package_id\":" << quote(artifact.package_id)
            << ",\"experiment_id\":" << quote(artifact.experiment_id)
            << ",\"physical_run_id\":" << quote(artifact.physical_run_id)
            << ",\"provenance\":{\"source_mode\":"
            << quote(Core::to_string(artifact.provenance.source_mode)) << ",\"calibration_level\":"
            << quote(Core::to_string(artifact.provenance.calibration_level))
            << ",\"allowed_claim_scope\":"
            << quote(Core::to_string(artifact.provenance.allowed_claim_scope))
            << ",\"source_id\":" << quote(artifact.provenance.source_id)
            << ",\"generation_path\":" << quote(artifact.provenance.generation_path)
            << ",\"capture_or_generation_time\":"
            << quote(artifact.provenance.capture_or_generation_time)
            << ",\"upstream_tooling\":" << quote(artifact.provenance.upstream_tooling)
            << ",\"trace_kind\":" << quote(artifact.provenance.trace_kind) << ",\"notes\":[";
        for (std::size_t note_index = 0; note_index < artifact.provenance.notes.size();
             ++note_index) {
            if (note_index)
                out << ',';
            out << quote(artifact.provenance.notes[note_index]);
        }
        out << "]}"
            << ",\"claim_scope\":" << quote(artifact.claim_scope)
            << ",\"available\":" << (artifact.available ? "true" : "false") << "}";
    }
    out << "],\"object_catalog\":{\"metric_ids\":[";
    auto write_ids = [&out](const std::set<std::string> &ids) {
        std::size_t id_index = 0;
        for (const auto &id : ids) {
            if (id_index++)
                out << ',';
            out << quote(id);
        }
    };
    write_ids(bundle.objects.metric_ids);
    out << "],\"request_ids\":[";
    write_ids(bundle.objects.request_ids);
    out << "],\"phase_ids\":[";
    write_ids(bundle.objects.phase_ids);
    out << "],\"model_execution_call_ids\":[";
    write_ids(bundle.objects.model_execution_call_ids);
    out << "],\"execution_fragment_ids\":[";
    write_ids(bundle.objects.execution_fragment_ids);
    out << "],\"resource_operation_ids\":[";
    write_ids(bundle.objects.resource_operation_ids);
    out << "],\"model_parameter_ids\":[";
    write_ids(bundle.objects.model_parameter_ids);
    out << "],\"validation_check_ids\":[";
    write_ids(bundle.objects.validation_check_ids);
    out << "],\"resource_operation_kinds\":{";
    std::size_t resource_kind_index = 0;
    for (const auto &resource : bundle.objects.resource_operation_kinds) {
        if (resource_kind_index++)
            out << ',';
        out << quote(resource.first) << ':' << quote(resource.second);
    }
    out << "},\"conflicting_resource_operation_ids\":[";
    write_ids(bundle.objects.conflicting_resource_operation_ids);
    out << "],\"conflicting_operation_identity_ids\":[";
    write_ids(bundle.objects.conflicting_operation_identity_ids);
    out << "],\"unresolved_subject_references\":[";
    write_ids(bundle.objects.unresolved_subject_references);
    out << "],\"conflicting_subject_phase_references\":[";
    write_ids(bundle.objects.conflicting_subject_phase_references);
    out << "],\"duplicate_request_ids\":[";
    write_ids(bundle.objects.duplicate_request_ids);
    out << "],\"duplicate_validation_check_ids\":[";
    write_ids(bundle.objects.duplicate_validation_check_ids);
    out << "],\"relationship_edges\":[";
    std::size_t edge_index = 0;
    for (const auto &edge : bundle.objects.relationship_edges) {
        if (edge_index++)
            out << ',';
        out << "[" << quote(edge.first) << "," << quote(edge.second) << "]";
    }
    out << "]},\"object_catalog_verified\":" << (bundle.object_catalog_verified ? "true" : "false")
        << ",\"calibration_workflow_passed\":"
        << (bundle.calibration_workflow_passed ? "true" : "false")
        << ",\"independent_held_out_validation\":"
        << (bundle.independent_held_out_validation ? "true" : "false") << ",\"evidence_links\":[";
    for (std::size_t i = 0; i < bundle.evidence_links.size(); ++i) {
        if (i)
            out << ',';
        const auto &link = bundle.evidence_links[i];
        out << "{\"link_id\":" << quote(link.link_id) << ",\"metric_id\":" << quote(link.metric_id)
            << ",\"request_id\":" << quote(link.request_id)
            << ",\"phase_id\":" << quote(link.phase_id)
            << ",\"model_execution_call_id\":" << quote(link.model_execution_call_id)
            << ",\"execution_fragment_id\":" << quote(link.execution_fragment_id)
            << ",\"resource_operation_id\":" << quote(link.resource_operation_id)
            << ",\"resource_kind\":" << quote(link.resource_kind)
            << ",\"model_parameter_id\":" << quote(link.model_parameter_id)
            << ",\"calibration_asset_id\":" << quote(link.calibration_asset_id)
            << ",\"validation_check_id\":" << quote(link.validation_check_id)
            << ",\"computation\":" << quote(link.computation)
            << ",\"observation_id\":" << quote(link.observation_id) << "}";
    }
    out << "],\"artifact_count\":" << bundle.artifacts.size()
        << ",\"evidence_link_count\":" << bundle.evidence_links.size()
        << ",\"report_identity\":" << quote(evidence_report_identity(bundle, decision)) << "}";
    return out.str();
}

std::string to_json(const CalibrationEvidenceValidationResult &result) {
    std::ostringstream out;
    out << "{\"status\":" << quote(Core::to_string(result.result.status))
        << ",\"run_identity\":" << quote(result.run_identity)
        << ",\"report_identity\":" << quote(result.report_identity)
        << ",\"requested_claim_scope\":" << quote(result.claim_scope.requested_scope)
        << ",\"effective_claim_scope\":" << quote(result.claim_scope.effective_scope)
        << ",\"downgraded\":" << (result.claim_scope.downgraded ? "true" : "false")
        << ",\"errors\":[";
    for (std::size_t i = 0; i < result.result.errors.size(); ++i) {
        if (i)
            out << ',';
        const auto &error = result.result.errors[i];
        out << "{\"code\":" << quote(error.code) << ",\"message\":" << quote(error.message)
            << ",\"field_path\":" << quote(error.field_path) << "}";
    }
    out << "]}";
    return out.str();
}

} // namespace S8
} // namespace TileSim
