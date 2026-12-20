#include "Core/TracePackageObjects.h"

#include "Core/ExecutionPartitionProgram.h"
#include "Core/JsonValue.h"
#include "Core/TextSupport.h"
#include "Core/TraceIterationEvents.h"
#include "Core/TraceResourceEvents.h"
#include "Core/Sha256.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <set>
#include <sstream>
#include <stdexcept>

namespace TileSim::Core {
namespace {

const std::vector<std::string> kRoles = {"request",        "batch",    "iteration",
                                         "tile_execution", "kv_cache", "network_flow"};

[[noreturn]] void fail(const std::string &code, const std::string &role,
                       const std::string &location, const std::string &reason) {
    throw std::invalid_argument(code + " role=" + role + " location=" + location +
                                " reason=" + reason);
}

const JsonObject &object(const JsonValue &value, const std::string &role,
                         const std::string &location) {
    if (!value.is_object())
        fail("TRACE_OBJECT_TYPE_INVALID", role, location, "object_required");
    return value.as_object();
}

const JsonValue &member(const JsonObject &value, const char *key, const std::string &role,
                        const std::string &location, bool required = true) {
    const auto it = value.find(key);
    if (it == value.end()) {
        if (required)
            fail("TRACE_OBJECT_MISSING_FIELD", role, location + "." + key, "field_required");
        static const JsonValue null_value{nullptr};
        return null_value;
    }
    return it->second;
}

std::string string_field(const JsonObject &value, const char *key, const std::string &role,
                         const std::string &location, bool required = true) {
    const JsonValue &item = member(value, key, role, location, required);
    if (!required && item.is_null())
        return {};
    if (!item.is_string() || item.as_string().empty())
        fail("TRACE_OBJECT_FIELD_INVALID", role, location + "." + key, "nonempty_string_required");
    return item.as_string();
}

uint64_t uint_field(const JsonObject &value, const char *key, const std::string &role,
                    const std::string &location, bool required = true) {
    const JsonValue &item = member(value, key, role, location, required);
    if (!required && item.is_null())
        return 0;
    if (!item.is_number())
        fail("TRACE_OBJECT_FIELD_INVALID", role, location + "." + key,
             "nonnegative_integer_required");
    const std::string &token = item.as_number_token();
    uint64_t parsed = 0;
    const auto result = std::from_chars(token.data(), token.data() + token.size(), parsed);
    if (result.ec != std::errc{} || result.ptr != token.data() + token.size())
        fail("TRACE_OBJECT_FIELD_INVALID", role, location + "." + key,
             "exact_nonnegative_integer_required");
    return parsed;
}

int64_t signed_field(const JsonObject &value, const char *key, const std::string &role,
                     const std::string &location, bool required = true) {
    const JsonValue &item = member(value, key, role, location, required);
    if (!required && item.is_null())
        return 0;
    if (!item.is_number())
        fail("TRACE_OBJECT_FIELD_INVALID", role, location + "." + key, "integer_required");
    int64_t parsed = 0;
    const std::string &token = item.as_number_token();
    const auto result = std::from_chars(token.data(), token.data() + token.size(), parsed);
    if (result.ec != std::errc{} || result.ptr != token.data() + token.size())
        fail("TRACE_OBJECT_FIELD_INVALID", role, location + "." + key, "exact_integer_required");
    return parsed;
}

std::vector<std::string> string_array(const JsonObject &value, const char *key,
                                      const std::string &role, const std::string &location,
                                      bool required = true) {
    const JsonValue &item = member(value, key, role, location, required);
    if (!required && item.is_null())
        return {};
    if (!item.is_array())
        fail("TRACE_OBJECT_FIELD_INVALID", role, location + "." + key, "string_array_required");
    std::vector<std::string> result;
    std::set<std::string> seen;
    for (std::size_t index = 0; index < item.as_array().size(); ++index) {
        const JsonValue &entry = item.as_array()[index];
        if (!entry.is_string() || entry.as_string().empty() ||
            !seen.insert(entry.as_string()).second)
            fail("TRACE_OBJECT_FIELD_INVALID", role,
                 location + "." + key + "[" + std::to_string(index) + "]",
                 "unique_nonempty_string_required");
        result.push_back(entry.as_string());
    }
    return result;
}

std::string schema_field(const JsonObject &root, const std::string &role) {
    return string_field(root, "schema_version", role, "root");
}

bool role_schema(const std::string &schema, const std::string &role) {
    if (schema == "tilesim.canonical_request_bridge.v1")
        return role == "request" || role == "batch";
    if (role == "iteration" && schema == "tilesim.iteration_events.v1")
        return true;
    if (role == "tile_execution" && schema == "tilesim.execution_partition_program.v1")
        return true;
    if (role == "kv_cache" && schema == "tilesim.kv_cache_events.v1")
        return true;
    if (role == "network_flow" && schema == "tilesim.network_flow_events.v1")
        return true;
    return schema == "tilesim.trace." + role + ".v1";
}

bool looks_like_role_schema(const std::string &schema, const std::string &role) {
    if (role == "iteration" && schema.rfind("tilesim.iteration_events.", 0) == 0U)
        return true;
    if (role == "tile_execution" && schema.rfind("tilesim.execution_partition_program.", 0) == 0U)
        return true;
    if (role == "kv_cache" && schema.rfind("tilesim.kv_cache_events.", 0) == 0U)
        return true;
    if (role == "network_flow" && schema.rfind("tilesim.network_flow_events.", 0) == 0U)
        return true;
    return schema.rfind("tilesim.trace." + role + ".", 0) == 0U ||
           schema.rfind("tilesim." + role + ".", 0) == 0U ||
           schema.rfind("tilesim." + role + "_", 0) == 0U;
}

std::string window_key(const std::string &request_id, const std::string &phase, uint64_t begin,
                       uint64_t end) {
    return request_id + "|" + phase + "|" + std::to_string(begin) + "|" + std::to_string(end);
}

std::string stable_id(const std::string &prefix, const std::string &payload) {
    return prefix + "-" + TileSim::Core::sha256_content(payload).substr(0, 24U);
}

std::vector<std::string> field_list(const JsonObject &root, const char *key,
                                    const std::string &role, const std::string &location) {
    return string_array(root, key, role, location, false);
}

struct EvidenceFields {
    std::string source_mode;
    std::string source_id;
    std::string generation_method;
    std::string calibration_level;
    std::string allowed_claim_scope;
    std::vector<std::string> observed;
    std::vector<std::string> inferred;
};

void check_field_disjoint(const std::vector<std::string> &observed,
                          const std::vector<std::string> &inferred, const std::string &role,
                          const std::string &location) {
    std::set<std::string> seen(observed.begin(), observed.end());
    for (const auto &field : inferred) {
        if (seen.count(field) != 0U)
            fail("TRACE_OBJECT_EVIDENCE_CONFLICT", role, location,
                 "field_is_both_observed_and_inferred:" + field);
    }
}

EvidenceFields evidence_from(const JsonObject &root, const std::string &role,
                             const std::string &location) {
    const JsonObject *source = &root;
    auto evidence_it = root.find("evidence");
    if (evidence_it != root.end())
        source = &object(evidence_it->second, role, location + ".evidence");
    else if (root.find("trace_provenance") != root.end())
        source = &object(root.at("trace_provenance"), role, location + ".trace_provenance");

    EvidenceFields result;
    result.source_mode = string_field(*source, "source_mode", role, location, false);
    result.source_id = string_field(*source, "source_id", role, location, false);
    result.generation_method = string_field(*source, "generation_method", role, location, false);
    result.calibration_level = string_field(*source, "calibration_level", role, location, false);
    result.allowed_claim_scope =
        string_field(*source, "allowed_claim_scope", role, location, false);
    result.observed = field_list(*source, "observed_fields", role, location);
    result.inferred = field_list(*source, "inferred_fields", role, location);
    check_field_disjoint(result.observed, result.inferred, role, location + ".evidence");
    return result;
}

EvidenceFields with_package_defaults(EvidenceFields evidence, const ResolvedTracePackage &package) {
    if (evidence.source_mode.empty())
        evidence.source_mode = to_string(package.manifest.provenance.source_mode);
    if (evidence.source_id.empty())
        evidence.source_id = package.manifest.provenance.source_id;
    if (evidence.calibration_level.empty())
        evidence.calibration_level = to_string(package.manifest.provenance.calibration_level);
    if (evidence.allowed_claim_scope.empty())
        evidence.allowed_claim_scope = to_string(package.manifest.provenance.allowed_claim_scope);
    if (evidence.generation_method.empty())
        evidence.generation_method = package.manifest.provenance.generation_path;
    return evidence;
}

void validate_identity_fields(const JsonObject &root, const ResolvedTracePackage &package,
                              const std::string &role, const std::string &location) {
    const auto check = [&](const char *field, const std::string &expected) {
        const std::string actual = string_field(root, field, role, location, false);
        if (!actual.empty() && actual != expected)
            fail("TRACE_OBJECT_SOURCE_CONFLICT", role, location + "." + field,
                 "package_identity_mismatch");
    };
    check("package_id", package.manifest.package_id);
    check("experiment_id", package.manifest.experiment_id);
    check("physical_run_id", package.manifest.physical_run_id);
}

void validate_evidence(const EvidenceFields &evidence, const ResolvedTracePackage &package,
                       const std::string &role, const std::string &location, bool require_source) {
    const TracePackageManifest &manifest = package.manifest;
    const std::string expected_mode = to_string(manifest.provenance.source_mode);
    const std::string expected_calibration = to_string(manifest.provenance.calibration_level);
    const std::string expected_claim = to_string(manifest.provenance.allowed_claim_scope);
    if (require_source &&
        (evidence.source_mode.empty() || evidence.source_id.empty() ||
         evidence.calibration_level.empty() || evidence.allowed_claim_scope.empty()))
        fail("TRACE_OBJECT_MISSING_FIELD", role, location + ".evidence", "source_fields_required");
    const auto compare = [&](const std::string &actual, const std::string &expected,
                             const char *field) {
        if (!actual.empty() && actual != expected)
            fail("TRACE_OBJECT_SOURCE_CONFLICT", role, location + ".evidence." + field,
                 "package_provenance_mismatch");
    };
    compare(evidence.source_mode, expected_mode, "source_mode");
    compare(evidence.source_id, manifest.provenance.source_id, "source_id");
    compare(evidence.calibration_level, expected_calibration, "calibration_level");
    if (!(evidence.allowed_claim_scope == "synthetic_consistency" &&
          expected_claim == "exploratory"))
        compare(evidence.allowed_claim_scope, expected_claim, "allowed_claim_scope");
    if (evidence.source_mode == "synthetic_trace" &&
        (evidence.calibration_level != "" && evidence.calibration_level != "uncalibrated"))
        fail("TRACE_OBJECT_SOURCE_CONFLICT", role, location + ".evidence",
             "synthetic_must_be_uncalibrated");
    check_field_disjoint(evidence.observed, evidence.inferred, role, location + ".evidence");
}

void require_normalized_evidence(const JsonObject &root, const std::string &role) {
    const auto evidence_it = root.find("evidence");
    const auto provenance_it = root.find("trace_provenance");
    const JsonValue *evidence_value = nullptr;
    if (evidence_it != root.end())
        evidence_value = &evidence_it->second;
    else if (provenance_it != root.end())
        evidence_value = &provenance_it->second;
    if (evidence_value == nullptr)
        fail("TRACE_OBJECT_MISSING_FIELD", role, "root.evidence", "evidence_required");
    if (!evidence_value->is_object())
        fail("TRACE_OBJECT_TYPE_INVALID", role, "root.evidence", "object_required");
    const auto &evidence = evidence_value->as_object();
    for (const char *field : {"source_mode", "source_id", "generation_method", "calibration_level",
                              "allowed_claim_scope", "observed_fields", "inferred_fields"})
        (void)member(evidence, field, role, "root.evidence");
}

TracePackageRoleSummary summary(const std::string &role, const TracePackageArtifact &artifact,
                                const std::string &schema, const EvidenceFields &evidence,
                                uint64_t count, bool executable, bool recognized) {
    TracePackageRoleSummary result;
    result.role = role;
    result.schema_version = schema;
    result.usage = artifact.usage;
    (void)recognized;
    result.status = executable ? "executable" : "evidence_only";
    result.source_mode = evidence.source_mode;
    result.source_id = evidence.source_id;
    result.generation_method = evidence.generation_method;
    result.calibration_level = evidence.calibration_level;
    result.allowed_claim_scope = evidence.allowed_claim_scope;
    result.object_count = count;
    result.observed_fields = evidence.observed;
    result.inferred_fields = evidence.inferred;
    return result;
}

const TracePackageArtifact &artifact_for(const TracePackageManifest &manifest,
                                         const std::string &role) {
    for (const auto &artifact : manifest.artifacts)
        if (artifact.semantic_role == role)
            return artifact;
    throw std::invalid_argument("TRACE_OBJECT_ROLE_MISSING role=" + role);
}

void add_inferred(TracePackageObjectLoadResult &result, const std::vector<std::string> &fields) {
    for (const auto &field : fields)
        if (std::find(result.inferred_fields.begin(), result.inferred_fields.end(), field) ==
            result.inferred_fields.end())
            result.inferred_fields.push_back(field);
}

void merge_fields(std::vector<std::string> &target, const std::vector<std::string> &fields) {
    for (const auto &field : fields)
        if (std::find(target.begin(), target.end(), field) == target.end())
            target.push_back(field);
}

void require_inferred_fields_allowed(const EvidenceFields &evidence,
                                     const std::vector<std::string> &fields,
                                     const std::string &role, const std::string &location) {
    for (const auto &field : fields)
        if (std::find(evidence.observed.begin(), evidence.observed.end(), field) !=
            evidence.observed.end())
            fail("TRACE_OBJECT_EVIDENCE_CONFLICT", role, location,
                 "observed_field_requires_value:" + field);
}

void parse_requests(const JsonObject &root, TracePackageObjectLoadResult &result,
                    const ResolvedTracePackage &package, const EvidenceFields &evidence,
                    const std::string &role) {
    const JsonValue &rows_value = member(root, "records", role, "root");
    if (!rows_value.is_array())
        fail("TRACE_OBJECT_FIELD_INVALID", role, "root.records", "array_required");
    uint64_t previous_arrival = 0;
    bool first = true;
    std::set<std::string> semantic_request_ids;
    for (std::size_t index = 0; index < rows_value.as_array().size(); ++index) {
        const std::string location = "root.records[" + std::to_string(index) + "]";
        const JsonObject &row = object(rows_value.as_array()[index], role, location);
        TracePackageRequestObject request;
        request.request_id = string_field(row, "request_id", role, location, false);
        request.model_id = string_field(row, "model_id", role, location);
        request.arrival_time_ps = uint_field(row, "arrival_time_ps", role, location);
        request.input_tokens = uint_field(row, "input_tokens", role, location, false);
        if (row.find("input_tokens") == row.end())
            request.input_tokens = uint_field(row, "prompt_tokens", role, location);
        request.output_tokens = uint_field(row, "output_tokens", role, location, false);
        if (row.find("output_tokens") == row.end())
            request.output_tokens = uint_field(row, "decode_tokens", role, location);
        if (request.input_tokens == 0U && request.output_tokens == 0U)
            fail("TRACE_OBJECT_TOKEN_COUNT_INVALID", role, location,
                 "request_work_tokens_required");
        request.priority = signed_field(row, "priority", role, location, false);
        if (row.find("priority") == row.end())
            request.priority = signed_field(row, "priority_class", role, location, false);
        request.observed_fields = evidence.observed;
        request.inferred_fields = evidence.inferred;
        bool generated_request_id = false;
        if (request.request_id.empty()) {
            const std::string native =
                string_field(row, "native_request_id", role, location, false);
            if (native.empty())
                fail("TRACE_OBJECT_MISSING_FIELD", role, location + ".request_id",
                     "request_id_or_native_request_id_required");
            require_inferred_fields_allowed(evidence, {"request_id"}, role,
                                            location + ".request_id");
            request.request_id = stable_id("request", native + "|" + request.model_id + "|" +
                                                          std::to_string(request.arrival_time_ps));
            request.inferred_fields.push_back("request_id");
            generated_request_id = true;
        }
        if (generated_request_id && !result.requests_by_id.empty()) {
            const auto direct = result.requests_by_id.find(request.request_id);
            const bool direct_entry = direct != result.requests_by_id.end() &&
                                      std::find(direct->second.inferred_fields.begin(),
                                                direct->second.inferred_fields.end(),
                                                "request_object_from_entry_trace") !=
                                          direct->second.inferred_fields.end();
            if (!direct_entry) {
                std::string matched_entry_id;
                for (const auto &[entry_id, entry] : result.requests_by_id) {
                    if (std::find(entry.inferred_fields.begin(), entry.inferred_fields.end(),
                                  "request_object_from_entry_trace") == entry.inferred_fields.end())
                        continue;
                    if ((!entry.model_id.empty() && entry.model_id != request.model_id) ||
                        entry.arrival_time_ps != request.arrival_time_ps ||
                        entry.input_tokens != request.input_tokens ||
                        entry.output_tokens != request.output_tokens ||
                        entry.priority != request.priority)
                        continue;
                    if (!matched_entry_id.empty())
                        fail("TRACE_OBJECT_REFERENCE_INVALID", role, location + ".request_id",
                             "native_request_identity_ambiguous");
                    matched_entry_id = entry_id;
                }
                if (matched_entry_id.empty())
                    fail("TRACE_OBJECT_REFERENCE_INVALID", role, location + ".request_id",
                         "native_request_identity_not_found");
                request.request_id = matched_entry_id;
                request.inferred_fields.push_back("request_id_from_entry_trace");
            }
        }
        const auto entry_request = result.requests_by_id.find(request.request_id);
        if (entry_request == result.requests_by_id.end() ||
            std::find(entry_request->second.inferred_fields.begin(),
                      entry_request->second.inferred_fields.end(),
                      "request_object_from_entry_trace") ==
                entry_request->second.inferred_fields.end()) {
            bool has_entry_requests = false;
            for (const auto &[entry_id, entry] : result.requests_by_id) {
                (void)entry_id;
                if (std::find(entry.inferred_fields.begin(), entry.inferred_fields.end(),
                              "request_object_from_entry_trace") != entry.inferred_fields.end()) {
                    has_entry_requests = true;
                    break;
                }
            }
            if (has_entry_requests)
                fail("TRACE_OBJECT_REFERENCE_INVALID", role, location + ".request_id",
                     "semantic_request_not_in_entry_trace:" + request.request_id);
        }
        if (!semantic_request_ids.insert(request.request_id).second)
            fail("TRACE_OBJECT_DUPLICATE_ID", role, location + ".request_id",
                 "duplicate_request_id");
        if (!first && request.arrival_time_ps < previous_arrival)
            fail("TRACE_OBJECT_TIME_ORDER_INVALID", role, location + ".arrival_time_ps",
                 "arrival_time_decreased");
        first = false;
        previous_arrival = request.arrival_time_ps;
        const auto existing = result.requests_by_id.find(request.request_id);
        if (existing == result.requests_by_id.end()) {
            result.requests_by_id.emplace(request.request_id, request);
        } else {
            const bool entry_fallback = std::find(existing->second.inferred_fields.begin(),
                                                  existing->second.inferred_fields.end(),
                                                  "request_object_from_entry_trace") !=
                                        existing->second.inferred_fields.end();
            if (entry_fallback) {
                const auto &entry = existing->second;
                if ((!entry.model_id.empty() && entry.model_id != request.model_id) ||
                    entry.arrival_time_ps != request.arrival_time_ps ||
                    entry.input_tokens != request.input_tokens ||
                    entry.output_tokens != request.output_tokens ||
                    entry.priority != request.priority)
                    fail("TRACE_OBJECT_REFERENCE_INVALID", role, location + ".request_id",
                         "entry_and_semantic_request_conflict");
                request.inferred_fields.push_back("request_object_from_entry_trace");
                result.requests_by_id[request.request_id] = request;
            } else {
                fail("TRACE_OBJECT_DUPLICATE_ID", role, location + ".request_id",
                     "duplicate_request_id");
            }
        }
        add_inferred(result, request.inferred_fields);
    }
    bool has_entry_requests = false;
    for (const auto &[entry_id, entry] : result.requests_by_id) {
        (void)entry_id;
        if (std::find(entry.inferred_fields.begin(), entry.inferred_fields.end(),
                      "request_object_from_entry_trace") != entry.inferred_fields.end()) {
            has_entry_requests = true;
            break;
        }
    }
    if (has_entry_requests) {
        for (const auto &semantic_id : semantic_request_ids) {
            const auto found = result.requests_by_id.find(semantic_id);
            if (found == result.requests_by_id.end() ||
                std::find(found->second.inferred_fields.begin(),
                          found->second.inferred_fields.end(),
                          "request_object_from_entry_trace") == found->second.inferred_fields.end())
                fail("TRACE_OBJECT_REFERENCE_INVALID", role, "root.records.request_id",
                     "semantic_request_not_in_entry_trace:" + semantic_id);
        }
        for (const auto &[entry_id, entry] : result.requests_by_id) {
            if (std::find(entry.inferred_fields.begin(), entry.inferred_fields.end(),
                          "request_object_from_entry_trace") == entry.inferred_fields.end())
                continue;
            if (semantic_request_ids.find(entry_id) == semantic_request_ids.end())
                fail("TRACE_OBJECT_REFERENCE_INVALID", role, "root.records.request_id",
                     "entry_request_not_in_semantic_trace:" + entry_id);
        }
    }
    if (result.requests_by_id.empty())
        fail("TRACE_OBJECT_MISSING_FIELD", role, "root.records", "at_least_one_request_required");
    (void)package;
}

void parse_entry_requests(const ResolvedTracePackage &package,
                          TracePackageObjectLoadResult &result) {
    const JsonValue parsed = JsonParser(package.entry_trace_content).parse();
    if (!parsed.is_object())
        return;
    const auto &root = parsed.as_object();
    const auto it = root.find("requests");
    if (it == root.end() || !it->second.is_array())
        return;
    const auto engine = string_field(root, "engine_type", "request", "entry_trace", false);
    const auto version = string_field(root, "engine_semantic_version", "request", "entry_trace", false);
    const bool has_observed_phase = std::any_of(it->second.as_array().begin(), it->second.as_array().end(),
        [](const JsonValue &value) {
            if (!value.is_object()) return false;
            const auto phase = value.as_object().find("phase");
            return phase != value.as_object().end() && phase->second.is_string() &&
                (phase->second.as_string() == "prefill" || phase->second.as_string() == "decode");
        });
    const bool phase_replay = has_observed_phase && package.manifest.entry.boundary == SubsystemId::S1 &&
        package.manifest.provenance.source_mode == TraceSourceMode::RealTrace &&
        ((engine == "vllm" && version == "vllm.0.6.semantic.v1") ||
         (engine == "sglang" && version == "sglang.0.4.semantic.v1") ||
         (engine == "tensorrt_llm" && version == "tensorrt_llm.0.12.semantic.v1"));
    std::set<std::string> seen_request_ids;
    uint64_t previous_arrival = 0;
    bool first = true;
    for (std::size_t index = 0; index < it->second.as_array().size(); ++index) {
        const std::string location = "entry_trace.requests[" + std::to_string(index) + "]";
        const JsonValue &row_value = it->second.as_array()[index];
        if (!row_value.is_object())
            fail("TRACE_OBJECT_TYPE_INVALID", "request", location, "object_required");
        const auto &row = row_value.as_object();
        TracePackageRequestObject request;
        request.request_id = string_field(row, "request_id", "request", location);
        const auto phase = string_field(row, "phase", "request", location, false);
        if (phase_replay && phase != "prefill" && phase != "decode")
            fail("TRACE_OBJECT_FIELD_INVALID", "request", location + ".phase", "observed_phase_required");
        if (!seen_request_ids.insert(request.request_id).second && !phase_replay)
            fail("TRACE_OBJECT_DUPLICATE_ID", "request", location + ".request_id",
                 "duplicate_entry_request_id");
        request.model_id = string_field(row, "model_id", "request", location);
        request.arrival_time_ps = uint_field(row, "arrival_time_ps", "request", location);
        request.input_tokens = uint_field(row, "input_tokens", "request", location, false);
        if (row.find("input_tokens") == row.end())
            request.input_tokens = uint_field(row, "prompt_tokens", "request", location);
        request.output_tokens = uint_field(row, "output_tokens", "request", location, false);
        if (row.find("output_tokens") == row.end())
            request.output_tokens = uint_field(row, "decode_tokens", "request", location);
        if (request.input_tokens == 0U && request.output_tokens == 0U)
            fail("TRACE_OBJECT_TOKEN_COUNT_INVALID", "request", location,
                 "request_work_tokens_required");
        if (!first && request.arrival_time_ps < previous_arrival)
            fail("TRACE_OBJECT_TIME_ORDER_INVALID", "request", location + ".arrival_time_ps",
                 "arrival_time_decreased");
        first = false;
        previous_arrival = request.arrival_time_ps;
        request.priority = signed_field(row, "priority", "request", location, false);
        if (row.find("priority") == row.end())
            request.priority = signed_field(row, "priority_class", "request", location, false);
        if (phase_replay && phase == "prefill")
            request.output_tokens = 0; // S1 observed prefill emits no DecodeStep.
        request.inferred_fields = {"request_object_from_entry_trace"};
        const auto existing = result.requests_by_id.find(request.request_id);
        if (phase_replay && existing != result.requests_by_id.end()) {
            if (existing->second.model_id != request.model_id ||
                existing->second.priority != request.priority ||
                request.output_tokens > 9007199254740991ULL - existing->second.output_tokens)
                fail("TRACE_OBJECT_REFERENCE_INVALID", "request", location, "replay_request_conflict");
            existing->second.output_tokens += request.output_tokens;
            continue; // Preserve first arrival/input identity; later rows carry execution context.
        }
        if (existing == result.requests_by_id.end()) {
            result.requests_by_id.emplace(request.request_id, request);
        } else if ((!request.model_id.empty() && existing->second.model_id != request.model_id) ||
                   existing->second.arrival_time_ps != request.arrival_time_ps ||
                   existing->second.input_tokens != request.input_tokens ||
                   existing->second.output_tokens != request.output_tokens ||
                   existing->second.priority != request.priority) {
            fail("TRACE_OBJECT_REFERENCE_INVALID", "request", location + ".request_id",
                 "entry_and_semantic_request_conflict");
        }
    }
    add_inferred(result, {"request_object_from_entry_trace"});
}

void validate_chunked_prefill_declaration(const ResolvedTracePackage &package,
                                          const TracePackageObjectLoadResult &result) {
    std::string first_partial_call;
    std::string first_partial_request;
    for (const auto &[call_id, call] : result.model_calls_by_id) {
        if (call.phase != "prefill")
            continue;
        for (const auto &request_id : call.request_ids) {
            const auto request = result.requests_by_id.find(request_id);
            if (request == result.requests_by_id.end())
                continue;
            const uint64_t begin = call.token_begin.at(request_id);
            const uint64_t end = call.token_end.at(request_id);
            if (begin != 0U || end != request->second.input_tokens) {
                first_partial_call = call_id;
                first_partial_request = request_id;
                break;
            }
        }
        if (!first_partial_call.empty())
            break;
    }
    if (first_partial_call.empty())
        return;

    const JsonValue entry = JsonParser(package.entry_trace_content).parse();
    if (!entry.is_object())
        fail("TRACE_OBJECT_CHUNKED_PREFILL_REQUIRED", "iteration", "entry_trace.requested_features",
             "chunked_prefill_required");
    const auto feature_it = entry.as_object().find("requested_features");
    if (feature_it == entry.as_object().end() || !feature_it->second.is_array())
        fail("TRACE_OBJECT_CHUNKED_PREFILL_REQUIRED", "iteration", "entry_trace.requested_features",
             "chunked_prefill_required");
    bool declared = false;
    for (const auto &feature : feature_it->second.as_array()) {
        if (!feature.is_string() || feature.as_string().empty())
            fail("TRACE_OBJECT_FIELD_INVALID", "iteration", "entry_trace.requested_features",
                 "nonempty_string_array_required");
        declared = declared || feature.as_string() == "chunked_prefill";
    }
    if (!declared)
        fail("TRACE_OBJECT_CHUNKED_PREFILL_REQUIRED", "iteration", "entry_trace.requested_features",
             "chunked_prefill_required_for_partial_prefill:" + first_partial_call + ":" +
                 first_partial_request);
}

void parse_batches(const JsonObject &root, TracePackageObjectLoadResult &result,
                   const EvidenceFields &evidence, const std::string &role) {
    const JsonValue &rows = member(root, "records", role, "root");
    if (!rows.is_array())
        fail("TRACE_OBJECT_FIELD_INVALID", role, "root.records", "array_required");
    uint64_t previous_start = 0;
    bool first = true;
    for (std::size_t index = 0; index < rows.as_array().size(); ++index) {
        const std::string location = "root.records[" + std::to_string(index) + "]";
        const JsonObject &row = object(rows.as_array()[index], role, location);
        TracePackageBatchObject batch;
        batch.batch_id = string_field(row, "batch_id", role, location, false);
        batch.model_id = string_field(row, "model_id", role, location);
        if (row.find("start_time_ps") != row.end())
            batch.start_time_ps = uint_field(row, "start_time_ps", role, location);
        else if (row.find("batch_start_time_ps") != row.end())
            batch.start_time_ps = uint_field(row, "batch_start_time_ps", role, location);
        else
            fail("TRACE_OBJECT_MISSING_FIELD", role, location + ".start_time_ps",
                 "start_time_ps_or_batch_start_time_ps_required");
        batch.request_ids = string_array(row, "request_ids", role, location, false);
        if (batch.request_ids.empty())
            batch.request_ids = string_array(row, "members", role, location, false);
        batch.iteration_ids = string_array(row, "iteration_ids", role, location, false);
        if (batch.request_ids.empty())
            fail("TRACE_OBJECT_MISSING_FIELD", role, location + ".request_ids", "members_required");
        if (batch.batch_id.empty()) {
            require_inferred_fields_allowed(evidence, {"batch_id"}, role, location + ".batch_id");
            std::string payload = batch.model_id + "|" + std::to_string(batch.start_time_ps);
            for (const auto &id : batch.request_ids)
                payload += "|" + id;
            batch.batch_id = stable_id("batch", payload);
            batch.inferred_fields.push_back("batch_id");
        }
        batch.observed_fields = evidence.observed;
        batch.inferred_fields.insert(batch.inferred_fields.end(), evidence.inferred.begin(),
                                     evidence.inferred.end());
        for (const auto &request_id : batch.request_ids) {
            if (result.requests_by_id.find(request_id) == result.requests_by_id.end())
                fail("TRACE_OBJECT_REFERENCE_INVALID", role, location + ".request_ids",
                     "request_not_found:" + request_id);
            const auto &request = result.requests_by_id.at(request_id);
            if (!request.model_id.empty() && request.model_id != batch.model_id)
                fail("TRACE_OBJECT_REFERENCE_INVALID", role, location + ".model_id",
                     "batch_model_mismatch:" + request_id);
            result.parent_child_links.push_back({"request", request_id, "batch", batch.batch_id});
        }
        if (!first && batch.start_time_ps < previous_start)
            fail("TRACE_OBJECT_TIME_ORDER_INVALID", role, location + ".start_time_ps",
                 "batch_start_time_decreased");
        first = false;
        previous_start = batch.start_time_ps;
        if (!result.batches_by_id.emplace(batch.batch_id, batch).second)
            fail("TRACE_OBJECT_DUPLICATE_ID", role, location + ".batch_id", "duplicate_batch_id");
        add_inferred(result, batch.inferred_fields);
    }
}

void add_call(TracePackageObjectLoadResult &result, const TracePackageModelCallObject &call,
              const std::string &role, const std::string &location) {
    if (!result.model_calls_by_id.emplace(call.call_id, call).second)
        fail("TRACE_OBJECT_DUPLICATE_ID", role, location + ".call_id", "duplicate_call_id");
    result.model_call_order.push_back(call.call_id);
    auto batch_it = result.batches_by_id.find(call.batch_id);
    if (batch_it == result.batches_by_id.end()) {
        TracePackageBatchObject batch;
        batch.batch_id = call.batch_id;
        batch.request_ids = call.request_ids;
        batch.inferred_fields = {"batch_object_from_model_call"};
        if (!result.batches_by_id.emplace(batch.batch_id, batch).second)
            fail("TRACE_OBJECT_DUPLICATE_ID", role, location + ".batch_id", "duplicate_batch_id");
        add_inferred(result, {"batch_object_from_model_call"});
    }
    const auto &batch = result.batches_by_id.at(call.batch_id);
    for (const auto &request_id : call.request_ids) {
        if (result.requests_by_id.find(request_id) == result.requests_by_id.end())
            fail("TRACE_OBJECT_REFERENCE_INVALID", role, location + ".members",
                 "request_not_found:" + request_id);
        if (std::find(batch.request_ids.begin(), batch.request_ids.end(), request_id) ==
            batch.request_ids.end())
            fail("TRACE_OBJECT_REFERENCE_INVALID", role, location + ".batch_id",
                 "batch_member_missing:" + request_id);
        result.parent_child_links.push_back(
            {"request", request_id, "model_execution_call", call.call_id});
    }
    result.parent_child_links.push_back(
        {"batch", call.batch_id, "model_execution_call", call.call_id});
    result.parent_child_links.push_back(
        {"iteration", call.iteration_id, "model_execution_call", call.call_id});
}

void validate_runtime_replay_program(const RuntimeReplayProgram &replay,
                                     const TracePackageObjectLoadResult &result,
                                     const std::string &role, const std::string &location,
                                     bool require_complete) {
    std::map<std::string, uint64_t> prefilled;
    std::map<std::string, uint64_t> generated;
    for (std::size_t index = 0; index < replay.calls.size(); ++index) {
        const auto &call = replay.calls[index];
        for (const auto &request_id : call.request_ids) {
            const auto request = result.requests_by_id.find(request_id);
            if (request == result.requests_by_id.end())
                fail("TRACE_OBJECT_REFERENCE_INVALID", role,
                     location + ".calls[" + std::to_string(index) + "]",
                     "request_not_found:" + request_id);
            const uint64_t begin = call.token_begin.at(request_id);
            const uint64_t end = call.token_end.at(request_id);
            if (generated[request_id] == request->second.output_tokens)
                fail("TRACE_OBJECT_TOKEN_WINDOW_INVALID", role,
                     location + ".calls[" + std::to_string(index) + "]",
                     "request_already_complete:" + request_id);
            if (call.prefill) {
                if (generated[request_id] != 0U || begin != prefilled[request_id] ||
                    end > request->second.input_tokens)
                    fail("TRACE_OBJECT_TOKEN_WINDOW_INVALID", role,
                         location + ".calls[" + std::to_string(index) + "]",
                         "prefill_window_not_contiguous_or_bounded:" + request_id);
                prefilled[request_id] = end;
                if (end == request->second.input_tokens)
                    generated[request_id] = 1;
            } else {
                if (prefilled[request_id] != request->second.input_tokens ||
                    begin != generated[request_id] || end > request->second.output_tokens)
                    fail("TRACE_OBJECT_TOKEN_WINDOW_INVALID", role,
                         location + ".calls[" + std::to_string(index) + "]",
                         "decode_window_not_contiguous_or_bounded:" + request_id);
                generated[request_id] = end;
            }
        }
    }
    if (require_complete) {
        for (const auto &[request_id, request] : result.requests_by_id) {
            if (prefilled[request_id] != request.input_tokens ||
                generated[request_id] != request.output_tokens)
                fail("TRACE_OBJECT_TOKEN_WINDOW_INVALID", role, location,
                     "request_incomplete:" + request_id);
        }
    }
}

void add_replay_calls(const RuntimeReplayProgram &replay, TracePackageObjectLoadResult &result,
                      const EvidenceFields &evidence, const std::string &role,
                      bool allow_equivalent_existing = false, bool require_existing = false) {
    for (std::size_t index = 0; index < replay.calls.size(); ++index) {
        const auto &source = replay.calls[index];
        TracePackageModelCallObject call;
        call.call_id = source.call_id;
        call.batch_id = source.batch_id;
        call.iteration_id = source.iteration_id;
        call.phase = source.prefill ? "prefill" : "decode";
        call.request_ids = source.request_ids;
        call.token_begin = source.token_begin;
        call.token_end = source.token_end;
        call.observed_fields = evidence.observed;
        call.inferred_fields = evidence.inferred;
        const auto existing = result.model_calls_by_id.find(call.call_id);
        if (require_existing && existing == result.model_calls_by_id.end())
            fail("TRACE_OBJECT_REFERENCE_INVALID", role,
                 "entry_trace.runtime_replay.calls[" + std::to_string(index) + "]",
                 "entry_and_semantic_iteration_conflict:" + call.call_id);
        if (allow_equivalent_existing && existing != result.model_calls_by_id.end()) {
            const auto &recorded = existing->second;
            if (recorded.batch_id != call.batch_id || recorded.iteration_id != call.iteration_id ||
                recorded.phase != call.phase || recorded.request_ids != call.request_ids ||
                recorded.token_begin != call.token_begin || recorded.token_end != call.token_end)
                fail("TRACE_OBJECT_REFERENCE_INVALID", role,
                     "entry_trace.runtime_replay.calls[" + std::to_string(index) + "]",
                     "entry_and_semantic_iteration_conflict:" + call.call_id);
            continue;
        }
        add_call(result, call, role, "root.runtime_replay.calls[" + std::to_string(index) + "]");
    }
}

void parse_iteration_content(const std::string &content, TracePackageObjectLoadResult &result,
                             const EvidenceFields &evidence, const std::string &role,
                             bool validate_runtime_semantics) {
    const JsonValue parsed = JsonParser(content).parse();
    if (!parsed.is_object())
        fail("TRACE_OBJECT_TYPE_INVALID", role, "root", "object_required");
    const JsonObject &root = parsed.as_object();
    const std::string schema = schema_field(root, role);
    if (schema == "tilesim.iteration_events.v1") {
        const TraceIterationEvents events = parse_trace_iteration_events(content);
        validate_runtime_replay_program(events.replay, result, role, "root.runtime_replay",
                                        validate_runtime_semantics);
        add_replay_calls(events.replay, result, evidence, role, !validate_runtime_semantics);
        return;
    }
    if (!role_schema(schema, role))
        fail("TRACE_OBJECT_SCHEMA_INVALID", role, "root.schema_version",
             "unsupported_schema_version");
    const auto rows_it =
        root.find("calls") != root.end() ? root.find("calls") : root.find("records");
    if (rows_it == root.end())
        fail("TRACE_OBJECT_MISSING_FIELD", role, "root.calls", "call_array_required");
    const JsonValue &rows = rows_it->second;
    if (!rows.is_array() || rows.as_array().empty())
        fail("TRACE_OBJECT_MISSING_FIELD", role, "root.calls", "nonempty_call_array_required");
    RuntimeReplayProgram normalized_replay;
    normalized_replay.source_id =
        evidence.source_id.empty() ? "normalized-iteration" : evidence.source_id;
    std::set<std::string> normalized_iteration_ids;
    for (std::size_t index = 0; index < rows.as_array().size(); ++index) {
        const auto &row = rows.as_array()[index];
        if (!row.is_object())
            fail("TRACE_OBJECT_TYPE_INVALID", role, "root.calls[]", "object_required");
        const JsonObject &call = row.as_object();
        // Reuse the runtime replay contract for token windows and its stable
        // duplicate/ordering checks.  Normalized iteration objects have the
        // same call/member shape by design.
        JsonObject normalized;
        const std::string phase = string_field(call, "phase", role, "root.calls[]");
        const JsonValue &members = member(call, "members", role, "root.calls[]");
        if (!members.is_array() || members.as_array().empty())
            fail("TRACE_OBJECT_MISSING_FIELD", role, "root.calls[].members",
                 "nonempty_members_required");
        std::string member_payload;
        for (const auto &item : members.as_array()) {
            if (!item.is_object())
                fail("TRACE_OBJECT_TYPE_INVALID", role, "root.calls[].members[]",
                     "object_required");
            const auto &member_object = item.as_object();
            member_payload +=
                string_field(member_object, "request_id", role, "root.calls[].members") + "|" +
                std::to_string(
                    uint_field(member_object, "token_begin", role, "root.calls[].members")) +
                "|" +
                std::to_string(
                    uint_field(member_object, "token_end", role, "root.calls[].members"));
        }
        std::string batch_id = string_field(call, "batch_id", role, "root.calls[]", false);
        std::string iteration_id = string_field(call, "iteration_id", role, "root.calls[]", false);
        std::string call_id = string_field(call, "call_id", role, "root.calls[]", false);
        EvidenceFields call_evidence = evidence;
        if (batch_id.empty()) {
            batch_id = stable_id("batch", member_payload);
            require_inferred_fields_allowed(evidence, {"batch_id"}, role, "root.calls[].batch_id");
            call_evidence.inferred.push_back("batch_id");
            add_inferred(result, {"batch_id"});
        }
        if (iteration_id.empty()) {
            std::string iteration_basis = phase;
            iteration_basis += '|';
            iteration_basis += member_payload;
            iteration_id = stable_id("iteration", iteration_basis);
            require_inferred_fields_allowed(evidence, {"iteration_id"}, role,
                                            "root.calls[].iteration_id");
            call_evidence.inferred.push_back("iteration_id");
            add_inferred(result, {"iteration_id"});
        }
        if (call_id.empty()) {
            std::string call_basis = batch_id;
            call_basis += '|';
            call_basis += iteration_id;
            call_id = stable_id("call", call_basis);
            require_inferred_fields_allowed(evidence, {"call_id"}, role, "root.calls[].call_id");
            call_evidence.inferred.push_back("call_id");
            add_inferred(result, {"call_id"});
        }
        normalized.emplace("call_id", JsonValue{call_id});
        normalized.emplace("batch_id", JsonValue{batch_id});
        normalized.emplace("iteration_id", JsonValue{iteration_id});
        normalized.emplace("phase", member(call, "phase", role, "root.calls[]"));
        normalized.emplace("members", members);
        JsonObject replay_root;
        replay_root.emplace("schema_version", JsonValue{"tilesim.runtime_replay.v1"});
        replay_root.emplace(
            "source_id",
            JsonValue{evidence.source_id.empty() ? "normalized-iteration" : evidence.source_id});
        JsonArray calls;
        calls.emplace_back(JsonValue{std::move(normalized)});
        replay_root.emplace("calls", JsonValue{std::move(calls)});
        JsonObject wrapper;
        wrapper.emplace("runtime_replay", JsonValue{std::move(replay_root)});
        const RuntimeReplayProgram replay = parse_runtime_replay(wrapper);
        if (!normalized_iteration_ids.insert(iteration_id).second)
            fail("TRACE_OBJECT_DUPLICATE_ID", role,
                 "root.calls[" + std::to_string(index) + "].iteration_id",
                 "duplicate_iteration_id");
        check_field_disjoint(call_evidence.observed, call_evidence.inferred, role,
                             "root.calls[" + std::to_string(index) + "].evidence");
        normalized_replay.calls.push_back(replay.calls.front());
        add_replay_calls(replay, result, call_evidence, role, !validate_runtime_semantics);
    }
    validate_runtime_replay_program(normalized_replay, result, role, "root.calls",
                                    validate_runtime_semantics);
}

EvidenceFields partition_evidence(const PartitionWindow &window) {
    const auto &e = window.partition.evidence;
    return {e.source_mode,         e.source_id,       e.generation_method, e.calibration_level,
            e.allowed_claim_scope, e.observed_fields, e.inferred_fields};
}

void validate_partition_model_identity(const ExecutionPartitionProgram &program,
                                       const TracePackageObjectLoadResult &result,
                                       const std::string &role) {
    for (const auto &[key, window] : program.windows) {
        (void)window;
        const auto &[request_id, prefill, begin, end] = key;
        (void)prefill;
        (void)begin;
        (void)end;
        const auto request = result.requests_by_id.find(request_id);
        if (request == result.requests_by_id.end())
            fail("TRACE_OBJECT_REFERENCE_INVALID", role, "root.windows[].request_id",
                 "request_not_found:" + request_id);
        if (request->second.model_id != program.model_id)
            fail("TRACE_OBJECT_REFERENCE_INVALID", role, "root.model_id",
                 "model_id_mismatch:" + request_id);
    }
}

void parse_execution_content(const std::string &content, TracePackageObjectLoadResult &result,
                             const ResolvedTracePackage &package, const std::string &role,
                             bool explicit_iteration) {
    const ExecutionPartitionProgram program = parse_execution_partition_program(content);
    validate_partition_model_identity(program, result, role);
    const std::size_t original_call_order_size = result.model_call_order.size();
    std::vector<RuntimeReplayCall> synthesized_calls;
    for (const auto &[key, window] : program.windows) {
        const EvidenceFields effective = partition_evidence(window);
        validate_evidence(effective, package, role, "root.windows[].partition.evidence", true);
        const auto &[request_id, prefill, begin, end] = key;
        const std::string phase = prefill ? "prefill" : "decode";
        const std::string key_text = window_key(request_id, phase, begin, end);
        std::string call_id;
        std::vector<std::string> generated_call_fields;
        for (const auto &[candidate_id, candidate] : result.model_calls_by_id) {
            if (candidate.phase != phase ||
                std::find(candidate.request_ids.begin(), candidate.request_ids.end(), request_id) ==
                    candidate.request_ids.end())
                continue;
            if (candidate.token_begin.at(request_id) == begin &&
                candidate.token_end.at(request_id) == end) {
                call_id = candidate_id;
                break;
            }
        }
        if (call_id.empty()) {
            if (explicit_iteration)
                fail("TRACE_OBJECT_REFERENCE_INVALID", role, "root.windows[].partition",
                     "model_execution_call_not_found:" + key_text);
            require_inferred_fields_allowed(effective,
                                            {"model_execution_call_id", "batch_id", "iteration_id"},
                                            role, "root.windows[].partition");
            const std::string inferred = stable_id("call", key_text);
            call_id = inferred;
            TracePackageModelCallObject call;
            call.call_id = call_id;
            std::string batch_basis = request_id;
            batch_basis += '|';
            batch_basis += phase;
            call.batch_id = stable_id("batch", batch_basis);
            call.iteration_id = stable_id("iteration", key_text);
            call.phase = phase;
            call.request_ids = {request_id};
            call.token_begin[request_id] = begin;
            call.token_end[request_id] = end;
            call.inferred_fields = {"model_execution_call_id", "batch_id", "iteration_id"};
            generated_call_fields = call.inferred_fields;
            RuntimeReplayCall replay_call;
            replay_call.call_id = call.call_id;
            replay_call.batch_id = call.batch_id;
            replay_call.iteration_id = call.iteration_id;
            replay_call.prefill = prefill;
            replay_call.request_ids = call.request_ids;
            replay_call.token_begin = call.token_begin;
            replay_call.token_end = call.token_end;
            synthesized_calls.push_back(std::move(replay_call));
            add_call(result, call, role, "root.windows[].partition");
            add_inferred(result, call.inferred_fields);
        }
        TracePackageExecutionWindowObject normalized;
        normalized.window_key = key_text;
        normalized.model_execution_call_id = call_id;
        normalized.request_id = request_id;
        normalized.phase = phase;
        normalized.token_begin = begin;
        normalized.token_end = end;
        normalized.source_id = effective.source_id;
        normalized.generation_method = effective.generation_method;
        normalized.observed_fields = effective.observed;
        normalized.inferred_fields = effective.inferred;
        merge_fields(normalized.inferred_fields, generated_call_fields);
        for (const auto &slice : window.partition.slices) {
            const std::string fragment_id = key_text + "::" + slice.local_partition_id;
            normalized.fragment_ids.push_back(fragment_id);
            result.parent_child_links.push_back(
                {"model_execution_call", call_id, "execution_fragment", fragment_id});
        }
        if (!result.execution_windows_by_key.emplace(key_text, normalized).second)
            fail("TRACE_OBJECT_DUPLICATE_ID", role, "root.windows[]", "duplicate_execution_window");
        result.parent_child_links.push_back(
            {"model_execution_call", call_id, "execution_window", key_text});
        add_inferred(result, normalized.inferred_fields);
    }

    if (!synthesized_calls.empty()) {
        std::sort(synthesized_calls.begin(), synthesized_calls.end(),
                  [](const RuntimeReplayCall &left, const RuntimeReplayCall &right) {
                      const std::string &left_request = left.request_ids.front();
                      const std::string &right_request = right.request_ids.front();
                      if (left_request != right_request)
                          return left_request < right_request;
                      if (left.prefill != right.prefill)
                          return left.prefill > right.prefill;
                      return left.token_begin.at(left_request) <
                             right.token_begin.at(right_request);
                  });
        RuntimeReplayProgram replay;
        replay.source_id = "execution_partition_synthetic";
        replay.calls.reserve(original_call_order_size + synthesized_calls.size());
        for (std::size_t index = 0; index < original_call_order_size; ++index) {
            const auto &call_id = result.model_call_order[index];
            const auto &call = result.model_calls_by_id.at(call_id);
            RuntimeReplayCall replay_call;
            replay_call.call_id = call_id;
            replay_call.batch_id = call.batch_id;
            replay_call.iteration_id = call.iteration_id;
            replay_call.prefill = call.phase == "prefill";
            replay_call.request_ids = call.request_ids;
            replay_call.token_begin = call.token_begin;
            replay_call.token_end = call.token_end;
            replay.calls.push_back(std::move(replay_call));
        }
        for (auto &call : synthesized_calls)
            replay.calls.push_back(std::move(call));
        validate_runtime_replay_program(replay, result, role, "root.windows", false);
    }

    // A partition program is executable only when it covers every request
    // member window of every normalized model-execution call.  Checking only
    // the partition-to-call direction would let inspect accept a partial
    // program that the DES lowering later rejects while walking the missing
    // call member.
    for (const auto &[call_id, call] : result.model_calls_by_id) {
        for (const auto &request_id : call.request_ids) {
            const std::string key =
                window_key(request_id, call.phase, call.token_begin.at(request_id),
                           call.token_end.at(request_id));
            const auto window = result.execution_windows_by_key.find(key);
            if (window == result.execution_windows_by_key.end() ||
                window->second.model_execution_call_id != call_id) {
                std::string detail = "execution_window_missing_for_call_member:";
                detail += call_id;
                detail += ":";
                detail += request_id;
                fail("TRACE_OBJECT_REFERENCE_INVALID", role, "root.windows[]", detail);
            }
        }
    }
}

void parse_kv_content(const std::string &content, TracePackageObjectLoadResult &result,
                      const EvidenceFields &fallback, const std::string &role) {
    const TraceKvEvents events = parse_trace_kv_events(content);
    const EvidenceFields evidence{
        events.evidence.source_mode,         events.evidence.source_id,
        events.evidence.generation_method,   events.evidence.calibration_level,
        events.evidence.allowed_claim_scope, events.evidence.observed_fields,
        events.evidence.inferred_fields};
    const EvidenceFields effective = evidence.source_id.empty() ? fallback : evidence;
    for (const auto &[key, bytes] : events.required_resident_bytes) {
        const std::string key_text =
            window_key(std::get<0>(key), std::get<1>(key) ? "prefill" : "decode", std::get<2>(key),
                       std::get<3>(key));
        auto window = result.execution_windows_by_key.find(key_text);
        if (window == result.execution_windows_by_key.end())
            fail("TRACE_OBJECT_REFERENCE_INVALID", role, "root.events[]",
                 "execution_window_not_found:" + key_text);
        TracePackageKvDemandObject demand;
        demand.window_key = key_text;
        demand.request_id = std::get<0>(key);
        demand.phase = std::get<1>(key) ? "prefill" : "decode";
        demand.token_begin = std::get<2>(key);
        demand.token_end = std::get<3>(key);
        demand.required_resident_bytes = bytes;
        demand.observed_fields = effective.observed;
        demand.inferred_fields = effective.inferred;
        if (!result.kv_demands_by_window.emplace(key_text, demand).second)
            fail("TRACE_OBJECT_DUPLICATE_ID", role, "root.events[]", "duplicate_kv_window");
        result.parent_child_links.push_back({"execution_window", key_text, "kv_demand", key_text});
    }
}

void parse_network_content(const std::string &content, TracePackageObjectLoadResult &result,
                           const EvidenceFields &fallback, const std::string &role) {
    const TraceNetworkEvents events = parse_trace_network_events(content);
    const EvidenceFields evidence{
        events.evidence.source_mode,         events.evidence.source_id,
        events.evidence.generation_method,   events.evidence.calibration_level,
        events.evidence.allowed_claim_scope, events.evidence.observed_fields,
        events.evidence.inferred_fields};
    const EvidenceFields effective = evidence.source_id.empty() ? fallback : evidence;
    for (const auto &[key, demand] : events.demands) {
        const auto &tuple = std::get<0>(key);
        const std::string request_id = std::get<0>(tuple);
        const std::string phase = std::get<1>(tuple) ? "prefill" : "decode";
        const uint64_t begin = std::get<2>(tuple), end = std::get<3>(tuple);
        const std::string local_partition_id = std::get<1>(key);
        const std::string key_text = window_key(request_id, phase, begin, end);
        std::string flow_key = key_text;
        flow_key += '|';
        flow_key += local_partition_id;
        std::string fragment_key = key_text;
        fragment_key += "::";
        fragment_key += local_partition_id;
        auto window = result.execution_windows_by_key.find(key_text);
        if (window == result.execution_windows_by_key.end())
            fail("TRACE_OBJECT_REFERENCE_INVALID", role, "root.events[]",
                 "execution_window_not_found:" + key_text);
        if (std::find(window->second.fragment_ids.begin(), window->second.fragment_ids.end(),
                      fragment_key) == window->second.fragment_ids.end())
            fail("TRACE_OBJECT_REFERENCE_INVALID TRACE_RESOURCE_EVENTS_INVALID", role,
                 "root.events[].local_partition_id",
                 "execution_fragment_not_found:" + local_partition_id);
        TracePackageNetworkDemandObject normalized;
        normalized.flow_key = flow_key;
        normalized.window_key = key_text;
        normalized.local_partition_id = local_partition_id;
        normalized.request_id = request_id;
        normalized.phase = phase;
        normalized.token_begin = begin;
        normalized.token_end = end;
        normalized.bytes = demand.bytes;
        normalized.chunk_bytes = demand.chunk_bytes;
        normalized.observed_fields = effective.observed;
        normalized.inferred_fields = effective.inferred;
        if (!result.network_demands_by_flow_key.emplace(flow_key, normalized).second)
            fail("TRACE_OBJECT_DUPLICATE_ID", role, "root.events[]", "duplicate_network_flow");
        result.parent_child_links.push_back(
            {"execution_window", key_text, "network_flow", flow_key});
    }
}

} // namespace

TracePackageObjectLoadResult
load_trace_package_objects(const ResolvedTracePackage &package,
                           bool external_execution_partitions_available) noexcept {
    TracePackageObjectLoadResult result;
    try {
        result.identity.package_id = package.manifest.package_id;
        result.identity.experiment_id = package.manifest.experiment_id;
        result.identity.physical_run_id = package.manifest.physical_run_id;
        result.identity.provenance = package.manifest.provenance;
        std::ostringstream snapshot;
        const auto part = [&snapshot](const std::string &value) {
            snapshot << value.size() << ':' << value;
        };
        part(package.manifest.schema_version);
        part(package.manifest.package_id);
        part(package.manifest.experiment_id);
        part(package.manifest.physical_run_id);
        part(package.manifest.producer_name);
        part(package.manifest.producer_version);
        part(to_string(package.manifest.provenance.source_mode));
        part(to_string(package.manifest.provenance.calibration_level));
        part(to_string(package.manifest.provenance.allowed_claim_scope));
        part(package.manifest.provenance.source_id);
        part(package.manifest.provenance.generation_path);
        part(package.manifest.provenance.capture_or_generation_time);
        part(package.manifest.provenance.upstream_tooling);
        part(package.manifest.provenance.trace_kind);
        for (const auto &note : package.manifest.provenance.notes)
            part(note);
        part(package.manifest.upstream_manifest_path);
        part(package.manifest.upstream_manifest_sha256);
        part(to_string(package.manifest.entry.boundary));
        part(package.manifest.entry.trace_kind);
        part(package.manifest.entry.relative_path);
        part(package.manifest.entry.sha256);
        part(package.entry_trace_content);
        part(external_execution_partitions_available ? "external_execution_partitions"
                                                     : "package_execution_partitions");
        for (const auto &artifact : package.manifest.artifacts) {
            part(artifact.semantic_role);
            part(artifact.relative_path);
            part(artifact.sha256);
            part(artifact.usage);
        }
        for (const auto &role : kRoles) {
            const auto it = package.artifact_contents_by_role.find(role);
            if (it == package.artifact_contents_by_role.end()) {
                result.missing_roles.push_back(role);
                continue;
            }
            const auto &artifact = artifact_for(package.manifest, role);
            part(role);
            part(artifact.usage);
            part(artifact.relative_path);
            part(it->second);
        }
        result.snapshot_digest = TileSim::Core::sha256_content(snapshot.str());
        if (!result.missing_roles.empty())
            fail("TRACE_OBJECT_ROLE_MISSING", "package", "artifact_contents_by_role",
                 result.missing_roles.front());

        // The entry workload is the only fallback source for requests and
        // recorded runtime calls.  It is already a verified content snapshot.
        parse_entry_requests(package, result);

        bool has_executable_iteration = false;
        bool has_normalized_iteration = false;
        bool has_executable_execution = false;
        bool has_executable_kv = false;
        bool has_executable_network = false;
        RuntimeReplayProgram entry_replay;
        bool entry_replay_loaded = false;
        for (const auto &role : kRoles) {
            const auto content_it = package.artifact_contents_by_role.find(role);
            if (content_it == package.artifact_contents_by_role.end())
                continue;
            const TracePackageArtifact &artifact = artifact_for(package.manifest, role);
            if (artifact.usage != "evidence_only") {
                result.executable_roles.push_back(role);
                if (role == "iteration")
                    has_executable_iteration = true;
                if (role == "tile_execution")
                    has_executable_execution = true;
                if (role == "kv_cache")
                    has_executable_kv = true;
                if (role == "network_flow")
                    has_executable_network = true;
                if (role == "iteration" || role == "tile_execution" || role == "kv_cache" ||
                    role == "network_flow")
                    result.loaded_event_inputs.push_back(role);
            }
        }
        if ((has_executable_kv || has_executable_network) && !has_executable_execution &&
            !external_execution_partitions_available)
            fail("TRACE_OBJECT_REFERENCE_INVALID", has_executable_kv ? "kv_cache" : "network_flow",
                 "root.events", "executable_resource_requires_execution_partitions");

        // Request and batch object files are commonly canonical bridge
        // evidence.  Parse their normalized records when present, while
        // retaining the historical evidence-only files unchanged.
        for (const std::string &role : {std::string("request"), std::string("batch")}) {
            const auto content_it = package.artifact_contents_by_role.find(role);
            if (content_it == package.artifact_contents_by_role.end())
                continue;
            const TracePackageArtifact &artifact = artifact_for(package.manifest, role);
            // A canonical bridge owns its request and batch binding in the
            // adapter.  The semantic wrapper is evidence-only, regardless of
            // the shape of its internal source records.
            bool normalized_schema = false;
            std::string parsed_schema;
            try {
                const JsonValue parsed = JsonParser(content_it->second).parse();
                if (!parsed.is_object())
                    throw std::invalid_argument("root object required");
                const auto &root = parsed.as_object();
                const std::string schema = schema_field(root, role);
                parsed_schema = schema;
                const bool normalized =
                    role_schema(schema, role) && !(schema == "tilesim.canonical_request_bridge.v1");
                normalized_schema = normalized;
                if (!normalized && looks_like_role_schema(schema, role))
                    fail("TRACE_OBJECT_SCHEMA_INVALID", role, "root.schema_version",
                         "unsupported_schema_version");
                EvidenceFields evidence = evidence_from(root, role, "root");
                validate_identity_fields(root, package, role, "root");
                if (normalized) {
                    require_normalized_evidence(root, role);
                    validate_evidence(evidence, package, role, "root", true);
                    if (role == "request")
                        parse_requests(root, result, package, evidence, role);
                    else
                        parse_batches(root, result, evidence, role);
                }
                TracePackageRoleSummary role_summary = summary(
                    role, artifact, schema, with_package_defaults(evidence, package),
                    role == "request" ? result.requests_by_id.size() : result.batches_by_id.size(),
                    artifact.usage != "evidence_only", normalized);
                result.role_summaries.push_back(std::move(role_summary));
                if (artifact.usage == "evidence_only")
                    result.evidence_only_roles.push_back(role);
            } catch (const std::exception &error) {
                // Canonical semantic artifacts are intentionally opaque
                // evidence unless the existing adapter has bound them.  Do
                // not turn those historical records into execution inputs.
                if (artifact.usage == "evidence_only" && !normalized_schema) {
                    if (looks_like_role_schema(parsed_schema, role))
                        throw;
                    TracePackageRoleSummary role_summary;
                    role_summary.role = role;
                    role_summary.schema_version = "legacy_evidence_only";
                    role_summary.usage = artifact.usage;
                    role_summary.status = "evidence_only";
                    result.role_summaries.push_back(std::move(role_summary));
                    result.evidence_only_roles.push_back(role);
                } else {
                    throw;
                }
                (void)error;
            }
        }

        // Load the verified entry replay before execution windows are matched.
        // It is an executable identity source even when the iteration artifact
        // itself is retained as evidence-only.
        if (!has_executable_iteration) {
            const JsonValue entry = JsonParser(package.entry_trace_content).parse();
            if (entry.is_object())
                entry_replay = parse_runtime_replay(entry.as_object());
            if (entry_replay.enabled()) {
                EvidenceFields inferred{
                    to_string(package.manifest.provenance.source_mode),
                    package.manifest.provenance.source_id,
                    "entry_trace_runtime_replay",
                    to_string(package.manifest.provenance.calibration_level),
                    to_string(package.manifest.provenance.allowed_claim_scope),
                    {},
                    {"model_execution_call_id", "batch_id", "iteration_id", "token_windows"}};
                validate_runtime_replay_program(entry_replay, result, "iteration",
                                                "entry_trace.runtime_replay", true);
                add_replay_calls(entry_replay, result, inferred, "iteration");
                add_inferred(result, inferred.inferred);
                entry_replay_loaded = true;
            }
        }

        for (const auto &role : {std::string("iteration"), std::string("tile_execution"),
                                 std::string("kv_cache"), std::string("network_flow")}) {
            const auto content_it = package.artifact_contents_by_role.find(role);
            if (content_it == package.artifact_contents_by_role.end())
                continue;
            const TracePackageArtifact &artifact = artifact_for(package.manifest, role);
            JsonValue parsed;
            try {
                parsed = JsonParser(content_it->second).parse();
            } catch (const std::exception &) {
                if (artifact.usage == "evidence_only") {
                    TracePackageRoleSummary legacy;
                    legacy.role = role;
                    legacy.schema_version = "legacy_evidence_only";
                    legacy.usage = artifact.usage;
                    legacy.status = "evidence_only";
                    result.role_summaries.push_back(std::move(legacy));
                    result.evidence_only_roles.push_back(role);
                    continue;
                }
                throw;
            }
            if (!parsed.is_object()) {
                if (artifact.usage == "evidence_only") {
                    TracePackageRoleSummary legacy;
                    legacy.role = role;
                    legacy.schema_version = "legacy_evidence_only";
                    legacy.usage = artifact.usage;
                    legacy.status = "evidence_only";
                    result.role_summaries.push_back(std::move(legacy));
                    result.evidence_only_roles.push_back(role);
                    continue;
                }
                fail("TRACE_OBJECT_TYPE_INVALID", role, "root", "object_required");
            }
            const JsonObject &root = parsed.as_object();
            const auto schema_it = root.find("schema_version");
            if (schema_it == root.end()) {
                if (artifact.usage == "evidence_only") {
                    TracePackageRoleSummary legacy;
                    legacy.role = role;
                    legacy.schema_version = "legacy_evidence_only";
                    legacy.usage = artifact.usage;
                    legacy.status = "evidence_only";
                    result.role_summaries.push_back(std::move(legacy));
                    result.evidence_only_roles.push_back(role);
                    continue;
                }
                fail("TRACE_OBJECT_MISSING_FIELD", role, "root.schema_version",
                     "schema_version_required");
            }
            const std::string schema = schema_field(root, role);
            EvidenceFields evidence = evidence_from(root, role, "root");
            validate_identity_fields(root, package, role, "root");
            const bool recognized = role_schema(schema, role);
            if (!recognized) {
                if (artifact.usage != "evidence_only" || looks_like_role_schema(schema, role))
                    fail("TRACE_OBJECT_SCHEMA_INVALID", role, "root.schema_version",
                         "unsupported_schema_version");
                EvidenceFields legacy_evidence = with_package_defaults(evidence, package);
                validate_evidence(legacy_evidence, package, role, "root", false);
                result.evidence_only_roles.push_back(role);
                result.role_summaries.push_back(
                    summary(role, artifact, schema, legacy_evidence, 0, false, false));
                continue;
            }
            // A recognized normalized iteration object is still a semantic
            // input even when the manifest retains it as evidence-only.  It
            // must carry its own complete provenance declaration; otherwise
            // package defaults would make an undeclared source appear
            // executable/inspectable evidence.
            if (role == "iteration")
                require_normalized_evidence(root, role);
            const bool execution_program_without_root_evidence =
                role == "tile_execution" && root.find("evidence") == root.end() &&
                root.find("trace_provenance") == root.end();
            if (!execution_program_without_root_evidence)
                validate_evidence(evidence, package, role, "root",
                                  artifact.usage != "evidence_only");
            const std::size_t inferred_before = result.inferred_fields.size();
            if ((artifact.usage != "evidence_only" || role == "iteration") &&
                ((role != "kv_cache" && role != "network_flow") || has_executable_execution)) {
                if (role == "iteration") {
                    parse_iteration_content(content_it->second, result, evidence, role,
                                            artifact.usage != "evidence_only");
                    has_normalized_iteration = true;
                } else if (role == "tile_execution") {
                    parse_execution_content(content_it->second, result, package, role,
                                            has_executable_iteration || entry_replay_loaded);
                } else if (role == "kv_cache") {
                    parse_kv_content(content_it->second, result, evidence, role);
                } else if (role == "network_flow") {
                    parse_network_content(content_it->second, result, evidence, role);
                }
            }
            uint64_t count = 0;
            EvidenceFields summary_evidence = evidence;
            if (role == "tile_execution") {
                const ExecutionPartitionProgram program =
                    parse_execution_partition_program(content_it->second);
                validate_partition_model_identity(program, result, role);
                if (!program.windows.empty()) {
                    if (execution_program_without_root_evidence)
                        summary_evidence = partition_evidence(program.windows.begin()->second);
                    for (const auto &[window_key_value, window] : program.windows) {
                        (void)window_key_value;
                        const EvidenceFields window_evidence = partition_evidence(window);
                        validate_evidence(window_evidence, package, role,
                                          "root.windows[].partition.evidence", true);
                        merge_fields(summary_evidence.observed, window_evidence.observed);
                        merge_fields(summary_evidence.inferred, window_evidence.inferred);
                    }
                }
            }
            if ((role == "iteration" || role == "tile_execution") &&
                result.inferred_fields.size() > inferred_before)
                merge_fields(
                    summary_evidence.inferred,
                    std::vector<std::string>(result.inferred_fields.begin() +
                                                 static_cast<std::ptrdiff_t>(inferred_before),
                                             result.inferred_fields.end()));
            if (role == "iteration")
                count = result.model_calls_by_id.size();
            else if (role == "tile_execution")
                count = result.execution_windows_by_key.size();
            else if (role == "kv_cache")
                count = result.kv_demands_by_window.size();
            else if (role == "network_flow")
                count = result.network_demands_by_flow_key.size();
            result.role_summaries.push_back(
                summary(role, artifact, schema, with_package_defaults(summary_evidence, package),
                        count, artifact.usage != "evidence_only", true));
            if (artifact.usage == "evidence_only")
                result.evidence_only_roles.push_back(role);
            add_inferred(result, evidence.inferred);
        }

        if (has_executable_execution && has_executable_kv) {
            for (const auto &[key, window] : result.execution_windows_by_key) {
                (void)window;
                if (result.kv_demands_by_window.find(key) == result.kv_demands_by_window.end())
                    fail("TRACE_OBJECT_REFERENCE_INVALID", "kv_cache", "root.events",
                         "kv_demand_not_found:" + key);
            }
        }
        if (has_executable_execution && has_executable_network) {
            const auto execution_content = package.artifact_contents_by_role.find("tile_execution");
            if (execution_content == package.artifact_contents_by_role.end())
                fail("TRACE_OBJECT_REFERENCE_INVALID", "network_flow", "root.events",
                     "execution_partitions_required");
            const ExecutionPartitionProgram program =
                parse_execution_partition_program(execution_content->second);
            std::size_t communication_count = 0;
            for (const auto &[key, window] : program.windows) {
                const auto &[request_id, prefill, begin, end] = key;
                const std::string phase = prefill ? "prefill" : "decode";
                const std::string key_text = window_key(request_id, phase, begin, end);
                for (const auto &[local_partition_id, resource] : window.resources) {
                    if (resource.descriptor.participants.empty())
                        continue;
                    ++communication_count;
                    std::string flow_key = key_text;
                    flow_key += '|';
                    flow_key += local_partition_id;
                    if (result.network_demands_by_flow_key.find(flow_key) ==
                        result.network_demands_by_flow_key.end())
                        fail("TRACE_OBJECT_REFERENCE_INVALID", "network_flow", "root.events",
                             "network_flow_not_found:" + flow_key);
                }
            }
            if (result.network_demands_by_flow_key.size() != communication_count)
                fail("TRACE_OBJECT_REFERENCE_INVALID", "network_flow", "root.events",
                     "network_flow_count_mismatch");
        }

        // If no explicit iteration event program is selected, recorded runtime
        // replay is still a useful normalized identity source.  It never turns
        // an evidence-only role into an executable event input.
        if (!has_executable_iteration && !entry_replay_loaded) {
            RuntimeReplayProgram replay;
            const JsonValue entry = JsonParser(package.entry_trace_content).parse();
            if (entry.is_object())
                replay = parse_runtime_replay(entry.as_object());
            if (replay.enabled()) {
                EvidenceFields inferred{
                    to_string(package.manifest.provenance.source_mode),
                    package.manifest.provenance.source_id,
                    "entry_trace_runtime_replay",
                    to_string(package.manifest.provenance.calibration_level),
                    to_string(package.manifest.provenance.allowed_claim_scope),
                    {},
                    {"model_execution_call_id", "batch_id", "iteration_id", "token_windows"}};
                validate_runtime_replay_program(replay, result, "iteration",
                                                "entry_trace.runtime_replay", true);
                if (has_normalized_iteration &&
                    replay.calls.size() != result.model_calls_by_id.size())
                    fail("TRACE_OBJECT_REFERENCE_INVALID", "iteration",
                         "entry_trace.runtime_replay.calls",
                         "entry_and_semantic_iteration_count_conflict");
                const std::size_t calls_before = result.model_calls_by_id.size();
                add_replay_calls(replay, result, inferred, "iteration", true,
                                 has_normalized_iteration);
                if (result.model_calls_by_id.size() > calls_before)
                    add_inferred(result, inferred.inferred);
            }
        }

        if (entry_replay_loaded && has_normalized_iteration) {
            if (entry_replay.calls.size() != result.model_calls_by_id.size())
                fail("TRACE_OBJECT_REFERENCE_INVALID", "iteration",
                     "entry_trace.runtime_replay.calls",
                     "entry_and_semantic_iteration_count_conflict");
            EvidenceFields inferred{
                to_string(package.manifest.provenance.source_mode),
                package.manifest.provenance.source_id,
                "entry_trace_runtime_replay",
                to_string(package.manifest.provenance.calibration_level),
                to_string(package.manifest.provenance.allowed_claim_scope),
                {},
                {"model_execution_call_id", "batch_id", "iteration_id", "token_windows"}};
            add_replay_calls(entry_replay, result, inferred, "iteration", true, true);
        }

        validate_chunked_prefill_declaration(package, result);

        // Ensure every inferred model call has a batch object and all links are
        // closed.  The parser above creates batches from calls only when the
        // package did not provide an explicit batch record.
        for (const auto &[id, call] : result.model_calls_by_id) {
            if (result.batches_by_id.find(call.batch_id) == result.batches_by_id.end())
                fail("TRACE_OBJECT_REFERENCE_INVALID", "iteration", "calls." + id,
                     "batch_not_found:" + call.batch_id);
            const auto &batch = result.batches_by_id.at(call.batch_id);
            if (!batch.iteration_ids.empty() &&
                std::find(batch.iteration_ids.begin(), batch.iteration_ids.end(),
                          call.iteration_id) == batch.iteration_ids.end())
                fail("TRACE_OBJECT_REFERENCE_INVALID", "iteration", "calls." + id,
                     "iteration_not_declared_by_batch:" + call.iteration_id);
            for (const auto &request_id : call.request_ids)
                if (result.requests_by_id.find(request_id) == result.requests_by_id.end())
                    fail("TRACE_OBJECT_REFERENCE_INVALID", "iteration", "calls." + id,
                         "request_not_found:" + request_id);
        }
        for (const auto &[batch_id, batch] : result.batches_by_id) {
            for (const auto &iteration_id : batch.iteration_ids) {
                bool found = false;
                for (const auto &[call_id, call] : result.model_calls_by_id) {
                    if (call.iteration_id == iteration_id && call.batch_id == batch_id) {
                        found = true;
                        (void)call_id;
                        break;
                    }
                }
                if (!found)
                    fail("TRACE_OBJECT_REFERENCE_INVALID", "batch", "batches." + batch_id,
                         "iteration_not_found:" + iteration_id);
            }
        }
        for (auto &role : result.role_summaries) {
            if (role.source_mode.empty())
                role.source_mode = to_string(package.manifest.provenance.source_mode);
            if (role.source_id.empty())
                role.source_id = package.manifest.provenance.source_id;
            if (role.generation_method.empty())
                role.generation_method = package.manifest.provenance.generation_path;
            if (role.calibration_level.empty())
                role.calibration_level = to_string(package.manifest.provenance.calibration_level);
            if (role.allowed_claim_scope.empty())
                role.allowed_claim_scope =
                    to_string(package.manifest.provenance.allowed_claim_scope);
        }
        if (has_executable_execution && has_executable_kv &&
            result.execution_windows_by_key.empty())
            fail("TRACE_OBJECT_REFERENCE_INVALID", "kv_cache", "root.events",
                 "execution_windows_required");
        if (has_executable_execution && has_executable_network &&
            result.execution_windows_by_key.empty())
            fail("TRACE_OBJECT_REFERENCE_INVALID", "network_flow", "root.events",
                 "execution_windows_required");
        (void)has_executable_execution;
        result.valid = true;
    } catch (const std::exception &error) {
        result.valid = false;
        const std::string message = error.what();
        if (message.find("TRACE_OBJECT_REFERENCE_INVALID") != std::string::npos ||
            message.find("TRACE_RESOURCE_EVENTS_INVALID") != std::string::npos)
            result.cross_package_reference_errors.push_back(message);
        result.errors.push_back(message);
    }
    return result;
}

std::string to_json(const TracePackageObjectLoadResult &result) {
    std::ostringstream out;
    const auto strings = [&out](const std::vector<std::string> &values) {
        out << '[';
        for (std::size_t i = 0; i < values.size(); ++i) {
            if (i)
                out << ',';
            out << '"' << escape_json_string(values[i]) << '"';
        }
        out << ']';
    };
    out << "{\"valid\":" << (result.valid ? "true" : "false") << ",\"package_id\":\""
        << escape_json_string(result.identity.package_id) << "\",\"experiment_id\":\""
        << escape_json_string(result.identity.experiment_id) << "\",\"physical_run_id\":\""
        << escape_json_string(result.identity.physical_run_id) << "\",\"snapshot_digest\":\""
        << escape_json_string(result.snapshot_digest) << "\",\"object_counts\":{"
        << "\"request\":" << result.requests_by_id.size()
        << ",\"batch\":" << result.batches_by_id.size()
        << ",\"iteration\":" << result.model_calls_by_id.size()
        << ",\"tile_execution\":" << result.execution_windows_by_key.size()
        << ",\"kv_cache\":" << result.kv_demands_by_window.size()
        << ",\"network_flow\":" << result.network_demands_by_flow_key.size()
        << "},\"missing_roles\":";
    strings(result.missing_roles);
    out << ",\"evidence_only_roles\":";
    strings(result.evidence_only_roles);
    out << ",\"executable_roles\":";
    strings(result.executable_roles);
    out << ",\"inferred_fields\":";
    strings(result.inferred_fields);
    out << ",\"loaded_event_inputs\":";
    strings(result.loaded_event_inputs);
    out << ",\"cross_package_reference_errors\":";
    strings(result.cross_package_reference_errors);
    out << ",\"role_sources\":[";
    for (std::size_t i = 0; i < result.role_summaries.size(); ++i) {
        const auto &role = result.role_summaries[i];
        if (i)
            out << ',';
        out << "{\"role\":\"" << escape_json_string(role.role) << "\",\"schema_version\":\""
            << escape_json_string(role.schema_version) << "\",\"usage\":\""
            << escape_json_string(role.usage) << "\",\"status\":\""
            << escape_json_string(role.status) << "\",\"object_count\":" << role.object_count
            << ",\"source_mode\":\"" << escape_json_string(role.source_mode)
            << "\",\"source_id\":\"" << escape_json_string(role.source_id)
            << "\",\"generation_method\":\"" << escape_json_string(role.generation_method)
            << "\",\"calibration_level\":\"" << escape_json_string(role.calibration_level)
            << "\",\"allowed_claim_scope\":\"" << escape_json_string(role.allowed_claim_scope)
            << "\",\"observed_fields\":";
        strings(role.observed_fields);
        out << ",\"inferred_fields\":";
        strings(role.inferred_fields);
        out << '}';
    }
    out << "],\"errors\":[";
    for (std::size_t i = 0; i < result.errors.size(); ++i) {
        if (i)
            out << ',';
        out << '"' << escape_json_string(result.errors[i]) << '"';
    }
    out << "]}";
    return out.str();
}

} // namespace TileSim::Core
