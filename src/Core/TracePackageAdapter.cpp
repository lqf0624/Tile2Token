#include "Core/TracePackageAdapter.h"
#include "Core/TracePackageObjects.h"

#include "Core/JsonValue.h"
#include "Core/ExecutionPartitionProgram.h"
#include "Core/TraceResourceEvents.h"
#include "Core/TraceIterationEvents.h"
#include "Core/LayerAdapters.h"
#include "Core/TextSupport.h"
#include "Core/Sha256.h"

#include <algorithm>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>

namespace TileSim {
namespace Core {

namespace {

constexpr std::uintmax_t kMaximumManifestBytes = std::uintmax_t{1024} * 1024U;
constexpr std::uintmax_t kMaximumPackageFileBytes = std::uintmax_t{64} * 1024U * 1024U;
constexpr std::size_t kMaximumMetadataCodePoints = 1024U;
const std::set<std::string> kRequiredSemanticRoles = {"request",        "batch",    "iteration",
                                                      "tile_execution", "kv_cache", "network_flow"};

std::size_t utf8_code_point_count(const std::string &text) {
    std::size_t count = 0U;
    std::size_t position = 0U;
    while (position < text.size()) {
        const auto lead = static_cast<unsigned char>(text[position]);
        std::size_t length = 0U;
        if (lead <= 0x7FU) {
            length = 1U;
        } else if (lead >= 0xC2U && lead <= 0xDFU) {
            length = 2U;
        } else if (lead >= 0xE0U && lead <= 0xEFU) {
            length = 3U;
        } else if (lead >= 0xF0U && lead <= 0xF4U) {
            length = 4U;
        } else {
            throw std::invalid_argument("metadata strings must contain valid UTF-8");
        }
        if (position + length > text.size()) {
            throw std::invalid_argument("metadata strings must contain valid UTF-8");
        }
        for (std::size_t offset = 1U; offset < length; ++offset) {
            const auto continuation = static_cast<unsigned char>(text[position + offset]);
            if ((continuation & 0xC0U) != 0x80U) {
                throw std::invalid_argument("metadata strings must contain valid UTF-8");
            }
        }
        const auto second = length > 1U ? static_cast<unsigned char>(text[position + 1U]) : 0U;
        if ((length == 3U &&
             ((lead == 0xE0U && second < 0xA0U) || (lead == 0xEDU && second >= 0xA0U))) ||
            (length == 4U &&
             ((lead == 0xF0U && second < 0x90U) || (lead == 0xF4U && second >= 0x90U)))) {
            throw std::invalid_argument("metadata strings must contain valid UTF-8");
        }
        position += length;
        ++count;
    }
    return count;
}

bool is_bounded_metadata_string(const JsonValue &value) {
    return value.is_string() && !value.as_string().empty() &&
           utf8_code_point_count(value.as_string()) <= kMaximumMetadataCodePoints;
}

const JsonValue &require_member(const JsonObject &object, const char *key, const char *path) {
    const auto it = object.find(key);
    if (it == object.end()) {
        throw std::invalid_argument(std::string("missing required field: ") + path + "." + key);
    }
    return it->second;
}

const JsonObject &require_object(const JsonObject &object, const char *key, const char *path) {
    const JsonValue &value = require_member(object, key, path);
    if (!value.is_object()) {
        throw std::invalid_argument(std::string("field must be an object: ") + path + "." + key);
    }
    return value.as_object();
}

std::string require_string(const JsonObject &object, const char *key, const char *path) {
    const JsonValue &value = require_member(object, key, path);
    if (!is_bounded_metadata_string(value)) {
        throw std::invalid_argument(std::string("field must be a bounded nonempty string: ") +
                                    path + "." + key);
    }
    return value.as_string();
}

void require_exact_fields(const JsonObject &object, const std::set<std::string> &allowed,
                          const std::string &path) {
    for (const auto &entry : object) {
        if (allowed.find(entry.first) == allowed.end()) {
            throw std::invalid_argument("unknown field: " + path + "." + entry.first);
        }
    }
}

std::vector<std::string> require_string_array(const JsonObject &object, const char *key,
                                              const char *path) {
    const JsonValue &member = require_member(object, key, path);
    if (!member.is_array()) {
        throw std::invalid_argument(std::string("field must be an array: ") + path + "." + key);
    }
    std::vector<std::string> result;
    for (const JsonValue &value : member.as_array()) {
        if (!is_bounded_metadata_string(value)) {
            std::string message = "array values must be bounded nonempty strings: ";
            message += path;
            message += ".";
            message += key;
            throw std::invalid_argument(message);
        }
        result.push_back(value.as_string());
    }
    return result;
}

std::string normalize_sha256(std::string value) {
    constexpr const char *prefix = "sha256:";
    if (value.rfind(prefix, 0) == 0U) {
        value.erase(0, 7U);
    }
    if (value.size() != 64U || !std::all_of(value.begin(), value.end(), [](const char character) {
            return (character >= '0' && character <= '9') || (character >= 'a' && character <= 'f');
        })) {
        throw std::invalid_argument(
            "SHA-256 must be 64 lowercase hexadecimal characters, with an optional sha256: prefix");
    }
    return value;
}

std::string read_manifest(const std::filesystem::path &path) {
    std::error_code error;
    const std::uintmax_t size = std::filesystem::file_size(path, error);
    if (error || size > kMaximumManifestBytes) {
        throw std::invalid_argument("Trace package manifest is missing or exceeds the 1 MiB limit");
    }
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        throw std::invalid_argument("unable to open Trace package manifest: " + path.string());
    }
    std::ostringstream buffer;
    buffer << input.rdbuf();
    if (!input.good() && !input.eof()) {
        throw std::invalid_argument("unable to read Trace package manifest: " + path.string());
    }
    return buffer.str();
}
std::string read_package_file(const std::filesystem::path &path) {
    std::error_code error;
    const std::uintmax_t size = std::filesystem::file_size(path, error);
    if (error || size > kMaximumPackageFileBytes) {
        throw std::invalid_argument("Trace package file is missing or exceeds the 64 MiB limit: " +
                                    path.string());
    }
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        throw std::invalid_argument("unable to open Trace package file: " + path.string());
    }
    std::ostringstream buffer;
    buffer << input.rdbuf();
    if (!input.good() && !input.eof()) {
        throw std::invalid_argument("unable to read Trace package file: " + path.string());
    }
    return buffer.str();
}

bool path_is_within(const std::filesystem::path &root, const std::filesystem::path &candidate) {
    auto root_it = root.begin();
    auto candidate_it = candidate.begin();
    for (; root_it != root.end() && candidate_it != candidate.end(); ++root_it, ++candidate_it) {
        if (*root_it != *candidate_it) {
            return false;
        }
    }
    return root_it == root.end();
}

std::filesystem::path resolve_package_file(const std::filesystem::path &manifest_path,
                                           const std::string &relative_path) {
    const std::filesystem::path candidate(relative_path);
    if (candidate.empty() || candidate.is_absolute()) {
        throw std::invalid_argument("Trace package paths must be relative to the manifest");
    }
    const std::filesystem::path root =
        std::filesystem::weakly_canonical(manifest_path.parent_path());
    std::filesystem::path resolved = std::filesystem::weakly_canonical(root / candidate);
    if (!path_is_within(root, resolved)) {
        throw std::invalid_argument("Trace package path escapes the manifest directory: " +
                                    relative_path);
    }
    std::error_code error;
    if (!std::filesystem::is_regular_file(resolved, error) || error) {
        throw std::invalid_argument("Trace package path is not a regular file: " + relative_path);
    }
    return resolved;
}

SubsystemId parse_entry_boundary(const std::string &value) {
    if (value == "S0")
        return SubsystemId::S0;
    if (value == "S1")
        return SubsystemId::S1;
    if (value == "S2")
        return SubsystemId::S2;
    if (value == "S3")
        return SubsystemId::S3;
    if (value == "S4")
        return SubsystemId::S4;
    if (value == "S5")
        return SubsystemId::S5;
    throw std::invalid_argument("entry_trace.boundary must be S0, S1, S2, S3, S4, or S5");
}

bool trace_kind_matches_boundary(const SubsystemId boundary, const std::string &trace_kind) {
    switch (boundary) {
    case SubsystemId::S0:
        return trace_kind == "s0_workload";
    case SubsystemId::S1:
        return trace_kind == "s1_runtime";
    case SubsystemId::S2:
        return trace_kind == "s2_execution" || trace_kind == "s2_kernel";
    case SubsystemId::S3:
        return trace_kind == "s3_memory";
    case SubsystemId::S4:
        return trace_kind == "s4_device";
    case SubsystemId::S5:
        return trace_kind == "s5_collective";
    default:
        return false;
    }
}

TraceProvenance parse_provenance(const JsonObject &object) {
    require_exact_fields(object,
                         {"source_mode", "calibration_level", "allowed_claim_scope", "source_id",
                          "generation_path", "capture_or_generation_time", "upstream_tooling",
                          "trace_kind", "notes"},
                         "trace_provenance");
    TraceProvenance provenance;
    provenance.source_mode =
        trace_source_mode_from_string(require_string(object, "source_mode", "trace_provenance"));
    provenance.calibration_level = calibration_level_from_string(
        require_string(object, "calibration_level", "trace_provenance"));
    provenance.allowed_claim_scope = allowed_claim_scope_from_string(
        require_string(object, "allowed_claim_scope", "trace_provenance"));
    provenance.source_id = require_string(object, "source_id", "trace_provenance");
    provenance.generation_path = require_string(object, "generation_path", "trace_provenance");
    provenance.capture_or_generation_time =
        require_string(object, "capture_or_generation_time", "trace_provenance");
    provenance.upstream_tooling = require_string(object, "upstream_tooling", "trace_provenance");
    provenance.trace_kind = require_string(object, "trace_kind", "trace_provenance");
    provenance.notes = require_string_array(object, "notes", "trace_provenance");
    if (provenance.notes.empty()) {
        throw std::invalid_argument("trace_provenance.notes must contain at least one item");
    }
    if (provenance.source_mode == TraceSourceMode::Unknown ||
        provenance.calibration_level == CalibrationLevel::Unknown ||
        provenance.allowed_claim_scope == AllowedClaimScope::Unknown) {
        throw std::invalid_argument("Trace package provenance uses an unknown evidence value");
    }
    if (provenance.trace_kind != "trace_package") {
        throw std::invalid_argument("Trace package provenance trace_kind must be trace_package");
    }
    if (provenance.source_mode == TraceSourceMode::SyntheticTrace &&
        (provenance.calibration_level != CalibrationLevel::Uncalibrated ||
         provenance.allowed_claim_scope != AllowedClaimScope::Exploratory)) {
        throw std::invalid_argument(
            "synthetic Trace packages must remain uncalibrated and exploratory");
    }
    if (provenance.source_mode == TraceSourceMode::CompatibilityHarnessTrace &&
        (provenance.calibration_level == CalibrationLevel::Calibrated ||
         provenance.calibration_level == CalibrationLevel::HeldOutValidated ||
         provenance.allowed_claim_scope == AllowedClaimScope::CalibratedPrediction ||
         provenance.allowed_claim_scope == AllowedClaimScope::HeldOutValidation)) {
        throw std::invalid_argument(
            "compatibility Trace packages cannot be calibrated or support calibrated "
            "prediction or held-out validation");
    }
    if (provenance.allowed_claim_scope == AllowedClaimScope::HeldOutValidation &&
        (provenance.source_mode != TraceSourceMode::RealTrace ||
         provenance.calibration_level != CalibrationLevel::HeldOutValidated)) {
        throw std::invalid_argument("held-out claim scope requires a real_trace package with "
                                    "held_out_validated calibration");
    }
    if (provenance.allowed_claim_scope == AllowedClaimScope::CalibratedPrediction &&
        provenance.calibration_level != CalibrationLevel::Calibrated &&
        provenance.calibration_level != CalibrationLevel::HeldOutValidated) {
        throw std::invalid_argument(
            "calibrated_prediction requires calibrated or held_out_validated evidence");
    }
    return provenance;
}

TraceProvenance load_entry_provenance(const TracePackageEntry &entry,
                                      const std::string &entry_path) {
    TraceLoader loader;
    TraceProvenance provenance;
    switch (entry.boundary) {
    case SubsystemId::S0:
        loader.load_s0_workload_trace(entry_path, &provenance);
        break;
    case SubsystemId::S1:
        loader.load_s1_runtime_trace(entry_path, &provenance);
        break;
    case SubsystemId::S2:
        if (entry.trace_kind == "s2_kernel") {
            loader.load_s2_kernel_trace(entry_path, &provenance);
        } else {
            loader.load_s2_execution_trace(entry_path, &provenance);
        }
        break;
    case SubsystemId::S3:
        loader.load_s3_memory_trace(entry_path, &provenance);
        break;
    case SubsystemId::S4:
        loader.load_s4_device_trace(entry_path, &provenance);
        break;
    case SubsystemId::S5:
        loader.load_s5_collective_trace(entry_path, &provenance);
        break;
    default:
        throw std::invalid_argument("unsupported Trace package entry boundary");
    }
    return provenance;
}

void validate_entry_provenance(const TraceProvenance &package_provenance,
                               const TracePackageEntry &entry,
                               const TraceProvenance &entry_provenance) {
    const auto require_match = [](const bool matches, const char *field) {
        if (!matches) {
            throw std::invalid_argument(
                std::string("entry Trace provenance conflicts with package provenance: ") + field);
        }
    };

    require_match(entry_provenance.source_mode == package_provenance.source_mode, "source_mode");
    require_match(entry_provenance.calibration_level == package_provenance.calibration_level,
                  "calibration_level");
    require_match(entry_provenance.allowed_claim_scope == package_provenance.allowed_claim_scope,
                  "allowed_claim_scope");
    require_match(entry_provenance.source_id == package_provenance.source_id, "source_id");
    require_match(entry_provenance.generation_path == package_provenance.generation_path,
                  "generation_path");
    require_match(entry_provenance.capture_or_generation_time ==
                      package_provenance.capture_or_generation_time,
                  "capture_or_generation_time");
    require_match(entry_provenance.upstream_tooling == package_provenance.upstream_tooling,
                  "upstream_tooling");
    require_match(entry_provenance.notes == package_provenance.notes, "notes");
    if (entry_provenance.trace_kind != entry.trace_kind) {
        throw std::invalid_argument("entry Trace kind conflicts with entry_trace.trace_kind");
    }
}

std::string json_string_array(const std::vector<std::string> &values) {
    std::ostringstream out;
    out << "[";
    for (std::size_t index = 0; index < values.size(); ++index) {
        if (index > 0U)
            out << ",";
        out << "\"" << escape_json_string(values[index]) << "\"";
    }
    out << "]";
    return out.str();
}

std::int64_t require_integer(const JsonObject &object, const char *key,
                             const std::string &path) {
    const JsonValue &value = require_member(object, key, path.c_str());
    if (!value.is_number()) {
        throw std::invalid_argument("field must be an integer: " + path + "." + key);
    }
    const std::string &token = value.as_number_token();
    std::int64_t result = 0;
    const auto parsed = std::from_chars(token.data(), token.data() + token.size(), result);
    if (parsed.ec != std::errc{} || parsed.ptr != token.data() + token.size()) {
        throw std::invalid_argument("field must be an integer: " + path + "." + key);
    }
    return result;
}

bool bind_request_semantics(const std::string &content, const std::string &entry_content,
                            const TracePackageManifest &manifest) {
    const JsonValue source = JsonParser(content).parse();
    if (!source.is_object()) {
        throw std::invalid_argument("request semantic artifact must be an object");
    }
    const JsonObject &source_object = source.as_object();
    if (require_string(source_object, "usage", "semantic.request") !=
        "request_input_and_evidence") {
        throw std::invalid_argument("Canonical request semantics must remain executable");
    }
    if (manifest.entry.boundary != SubsystemId::S0 ||
        require_string(source_object, "schema_version", "semantic.request") !=
            "tilesim.canonical_request_bridge.v1" ||
        require_string(source_object, "semantic_role", "semantic.request") != "request") {
        throw std::invalid_argument("executable request semantics require the supported S0 Canonical bridge");
    }
    if (require_string(source_object, "experiment_id", "semantic.request") !=
            manifest.experiment_id ||
        require_string(source_object, "physical_run_id", "semantic.request") !=
            manifest.physical_run_id ||
        require_string(source_object, "status", "semantic.request") != "available") {
        throw std::invalid_argument("executable request semantics conflict with package identity or status");
    }
    const JsonValue &records = require_member(source_object, "records", "semantic.request");
    const JsonValue entry = JsonParser(entry_content).parse();
    if (!records.is_array() || !entry.is_object()) {
        throw std::invalid_argument("executable request semantics require request arrays");
    }
    const JsonValue &requests = require_member(entry.as_object(), "requests", "entry_trace");
    if (!requests.is_array() || records.as_array().size() != requests.as_array().size()) {
        throw std::invalid_argument("semantic request count conflicts with executable entry");
    }
    const auto &source_rows = records.as_array();
    const auto &entry_rows = requests.as_array();
    std::set<std::string> request_ids;
    for (std::size_t index = 0; index < source_rows.size(); ++index) {
        if (!source_rows[index].is_object() || !entry_rows[index].is_object()) {
            throw std::invalid_argument("semantic requests and executable requests must be objects");
        }
        const JsonObject &source_row = source_rows[index].as_object();
        const JsonObject &entry_row = entry_rows[index].as_object();
        const std::string request_id =
            require_string(source_row, "request_id", "semantic.request.records[]");
        if (!request_ids.insert(request_id).second ||
            request_id != require_string(entry_row, "request_id", "entry_trace.requests[]")) {
            throw std::invalid_argument("semantic request identity or order conflicts with executable entry");
        }
        const auto source_group = source_row.find("business_group_id");
        const auto entry_group = entry_row.find("business_group_id");
        if ((source_group == source_row.end()) != (entry_group == entry_row.end()) ||
            (source_group != source_row.end() &&
             (require_string(source_row, "business_group_id", "semantic.request.records[]") !=
              require_string(entry_row, "business_group_id", "entry_trace.requests[]"))))
            throw std::invalid_argument("semantic request field conflicts with executable entry: business_group_id");
        for (const char *field : {"arrival_time_ps", "prompt_tokens", "decode_tokens",
                                  "priority_class"}) {
            if (require_integer(source_row, field, "semantic.request.records[]") !=
                require_integer(entry_row, field, "entry_trace.requests[]")) {
                throw std::invalid_argument(std::string("semantic request field conflicts with executable entry: ") +
                                            field);
            }
        }
    }
    return true;
}

bool equal_json(const JsonValue &left, const JsonValue &right) {
    if (left.value.index() != right.value.index()) {
        return false;
    }
    if (left.is_null()) {
        return true;
    }
    if (left.is_bool()) {
        return left.as_bool() == right.as_bool();
    }
    if (left.is_number()) {
        return left.as_number_token() == right.as_number_token();
    }
    if (left.is_string()) {
        return left.as_string() == right.as_string();
    }
    if (left.is_array()) {
        const JsonArray &a = left.as_array();
        const JsonArray &b = right.as_array();
        if (a.size() != b.size()) {
            return false;
        }
        for (std::size_t index = 0; index < a.size(); ++index) {
            if (!equal_json(a[index], b[index])) {
                return false;
            }
        }
        return true;
    }
    const JsonObject &a = left.as_object();
    const JsonObject &b = right.as_object();
    if (a.size() != b.size()) {
        return false;
    }
    for (const auto &field : a) {
        const auto match = b.find(field.first);
        if (match == b.end() || !equal_json(field.second, match->second)) {
            return false;
        }
    }
    return true;
}

bool bind_batch_semantics(const std::string &content, const std::string &entry_content,
                          const TracePackageManifest &manifest) {
    const JsonValue source = JsonParser(content).parse();
    if (!source.is_object()) {
        throw std::invalid_argument("batch semantic artifact must be an object");
    }
    const JsonObject &source_object = source.as_object();
    const std::string usage = require_string(source_object, "usage", "semantic.batch");
    const JsonValue entry = JsonParser(entry_content).parse();
    if (!entry.is_object()) {
        throw std::invalid_argument("executable batch semantics require an object entry");
    }
    const auto replay_it = entry.as_object().find("runtime_replay");
    if (replay_it == entry.as_object().end()) {
        if (usage != "evidence_only" || source_object.count("execution_projection") != 0U) {
            throw std::invalid_argument("Canonical batch semantics conflict with dynamic execution entry");
        }
        return false;
    }
    if (usage != "batch_structure_input_and_evidence") {
        throw std::invalid_argument("Canonical recorded batch semantics must remain executable");
    }
    if (manifest.entry.boundary != SubsystemId::S0 ||
        require_string(source_object, "schema_version", "semantic.batch") !=
            "tilesim.canonical_request_bridge.v1" ||
        require_string(source_object, "semantic_role", "semantic.batch") != "batch") {
        throw std::invalid_argument("executable batch semantics require the supported S0 Canonical bridge");
    }
    if (require_string(source_object, "experiment_id", "semantic.batch") !=
            manifest.experiment_id ||
        require_string(source_object, "physical_run_id", "semantic.batch") !=
            manifest.physical_run_id ||
        require_string(source_object, "status", "semantic.batch") != "available") {
        throw std::invalid_argument("executable batch semantics conflict with package identity or status");
    }
    const JsonValue &projection =
        require_member(source_object, "execution_projection", "semantic.batch");
    const JsonValue &replay = replay_it->second;
    if (!projection.is_object() || !replay.is_object() || !equal_json(projection, replay)) {
        throw std::invalid_argument("semantic batch structure conflicts with executable entry");
    }
    return true;
}

} // namespace

TracePackageLoadResult load_trace_package_manifest(const std::string &path) noexcept {
    TracePackageLoadResult result;
    try {
        const std::filesystem::path manifest_path = std::filesystem::weakly_canonical(path);
        JsonValue root = JsonParser(read_manifest(manifest_path)).parse();
        if (!root.is_object()) {
            throw std::invalid_argument("Trace package manifest root must be an object");
        }
        const JsonObject &object = root.as_object();
        require_exact_fields(object,
                             {"schema_version", "package_id", "producer", "identity",
                              "upstream_manifest", "trace_provenance", "entry_trace", "artifacts"},
                             "manifest");

        TracePackageManifest manifest;
        manifest.schema_version = require_string(object, "schema_version", "manifest");
        if (manifest.schema_version != "tilesim.trace_package.v1alpha1") {
            throw std::invalid_argument("unsupported Trace package schema_version");
        }
        manifest.package_id = require_string(object, "package_id", "manifest");

        const JsonObject &producer = require_object(object, "producer", "manifest");
        require_exact_fields(producer, {"name", "version"}, "producer");
        manifest.producer_name = require_string(producer, "name", "producer");
        manifest.producer_version = require_string(producer, "version", "producer");
        const bool canonical_bridge =
            manifest.producer_name == "tilesim-canonical-request-bridge";
        if (canonical_bridge && manifest.producer_version != "1" &&
            manifest.producer_version != "2") {
            throw std::invalid_argument("unsupported Canonical bridge producer version");
        }

        const JsonObject &identity = require_object(object, "identity", "manifest");
        require_exact_fields(identity, {"experiment_id", "physical_run_id"}, "identity");
        manifest.experiment_id = require_string(identity, "experiment_id", "identity");
        manifest.physical_run_id = require_string(identity, "physical_run_id", "identity");

        const JsonObject &upstream = require_object(object, "upstream_manifest", "manifest");
        require_exact_fields(upstream, {"path", "sha256"}, "upstream_manifest");
        manifest.upstream_manifest_path = require_string(upstream, "path", "upstream_manifest");
        manifest.upstream_manifest_sha256 =
            normalize_sha256(require_string(upstream, "sha256", "upstream_manifest"));

        manifest.provenance =
            parse_provenance(require_object(object, "trace_provenance", "manifest"));

        const JsonObject &entry = require_object(object, "entry_trace", "manifest");
        require_exact_fields(entry, {"boundary", "trace_kind", "path", "sha256"}, "entry_trace");
        manifest.entry.boundary =
            parse_entry_boundary(require_string(entry, "boundary", "entry_trace"));
        manifest.entry.trace_kind = require_string(entry, "trace_kind", "entry_trace");
        if (!trace_kind_matches_boundary(manifest.entry.boundary, manifest.entry.trace_kind)) {
            throw std::invalid_argument("entry Trace kind is incompatible with its boundary");
        }
        manifest.entry.relative_path = require_string(entry, "path", "entry_trace");
        manifest.entry.sha256 = normalize_sha256(require_string(entry, "sha256", "entry_trace"));

        const JsonValue &artifacts_value = require_member(object, "artifacts", "manifest");
        if (!artifacts_value.is_array() || artifacts_value.as_array().size() != 6U) {
            throw std::invalid_argument(
                "Trace package must contain exactly six semantic artifacts");
        }
        std::set<std::string> roles;
        std::set<std::string> paths;
        for (const JsonValue &value : artifacts_value.as_array()) {
            if (!value.is_object()) {
                throw std::invalid_argument("Trace package artifacts must be objects");
            }
            const JsonObject &artifact_object = value.as_object();
            require_exact_fields(artifact_object, {"semantic_role", "path", "sha256", "usage"},
                                 "artifacts[]");
            TracePackageArtifact artifact;
            artifact.semantic_role =
                require_string(artifact_object, "semantic_role", "artifacts[]");
            artifact.relative_path = require_string(artifact_object, "path", "artifacts[]");
            artifact.sha256 =
                normalize_sha256(require_string(artifact_object, "sha256", "artifacts[]"));
            if (artifact_object.count("usage") != 0U) {
                artifact.usage = require_string(artifact_object, "usage", "artifacts[]");
            }
            const bool supported_execution_usage =
                (artifact.semantic_role == "iteration" && artifact.usage == "iteration_events") ||
                (artifact.semantic_role == "tile_execution" && artifact.usage == "execution_events") ||
                (artifact.semantic_role == "kv_cache" && artifact.usage == "kv_events") ||
                (artifact.semantic_role == "network_flow" && artifact.usage == "network_events");
            if (artifact.usage != "evidence_only" && !supported_execution_usage) {
                throw std::invalid_argument("unsupported Trace package semantic artifact usage");
            }
            if (kRequiredSemanticRoles.find(artifact.semantic_role) ==
                kRequiredSemanticRoles.end()) {
                throw std::invalid_argument("unknown Trace package semantic role: " +
                                            artifact.semantic_role);
            }
            if (!roles.insert(artifact.semantic_role).second) {
                throw std::invalid_argument("duplicate Trace package semantic role: " +
                                            artifact.semantic_role);
            }
            if (!paths.insert(artifact.relative_path).second) {
                throw std::invalid_argument(
                    "semantic Trace package artifacts must use distinct paths");
            }
            manifest.artifacts.push_back(artifact);
        }
        if (roles != kRequiredSemanticRoles) {
            throw std::invalid_argument(
                "Trace package is missing one or more required semantic roles");
        }

        std::map<std::string, std::string> actual_hashes;
        const auto verify_file = [&](const std::string &relative_path,
                                     const std::string &expected) {
            std::filesystem::path resolved = resolve_package_file(manifest_path, relative_path);
            auto hash_it = actual_hashes.find(resolved.string());
            if (hash_it == actual_hashes.end()) {
                hash_it =
                    actual_hashes
                        .emplace(resolved.string(), TileSim::Core::sha256_file(resolved.string()))
                        .first;
            }
            if (hash_it->second != expected) {
                throw std::invalid_argument("SHA-256 mismatch for Trace package file: " +
                                            relative_path);
            }
            return resolved;
        };

        const auto upstream_path = verify_file(manifest.upstream_manifest_path, manifest.upstream_manifest_sha256);
        if (canonical_bridge) {
            const std::string upstream_content = read_package_file(upstream_path);
            const JsonValue upstream_value = JsonParser(upstream_content).parse();
            if (!upstream_value.is_object())
                throw std::invalid_argument("sealed bridge upstream manifest must be an object");
            const auto &upstream = upstream_value.as_object();
            if (require_string(upstream, "schema_version", "upstream") != "tilesim.canonical_request_bridge.v1" ||
                require_string(upstream, "experiment_id", "upstream") != manifest.experiment_id ||
                require_string(upstream, "physical_run_id", "upstream") != manifest.physical_run_id)
                throw std::invalid_argument("sealed bridge source identity mismatch");
            const auto &files = require_member(upstream, "files", "upstream");
            if (!files.is_array() || files.as_array().empty() || files.as_array().size() > 128)
                throw std::invalid_argument("sealed bridge source file list invalid");
            std::set<std::string> sealed;
            for (const auto &value : files.as_array()) {
                if (!value.is_object())
                    throw std::invalid_argument("sealed bridge source file record invalid");
                const auto &item = value.as_object();
                const auto name = require_string(item, "path", "sealed_source");
                if (!sealed.insert(name).second)
                    throw std::invalid_argument("duplicate sealed bridge source path");
                const auto content = read_package_file(resolve_package_file(manifest_path, name));
                if (Core::sha256_content(content) != normalize_sha256(require_string(item, "sha256", "sealed_source")))
                    throw std::invalid_argument("sealed source digest mismatch: " + name);
            }
            for (const auto *required : {"source/trace_manifest.json", "source/timeline.jsonl", "bridge_profile.json", "bridge_report.json", "entry_trace.json"})
                if (!sealed.count(required))
                    throw std::invalid_argument("incomplete sealed bridge snapshot");
            const std::string original_content = read_package_file(resolve_package_file(manifest_path, "source/trace_manifest.json"));
            const auto original_value = JsonParser(original_content).parse();
            if (!original_value.is_object()) throw std::invalid_argument("sealed source manifest invalid");
            const auto &original = original_value.as_object();
            const auto original_runs = require_string_array(original, "physical_run_ids", "source_manifest");
            if (require_string(original, "primary_physical_run_id", "source_manifest") != manifest.physical_run_id ||
                require_string(original, "experiment_id", "source_manifest") != manifest.experiment_id ||
                original_runs != std::vector<std::string>{manifest.physical_run_id})
                throw std::invalid_argument("sealed source identity mismatch");
            const auto &original_provenance = require_object(original, "trace_provenance", "source_manifest");
            if (require_string(original_provenance, "source_mode", "source_manifest") != to_string(manifest.provenance.source_mode))
                throw std::invalid_argument("sealed source mode mismatch");
        }
        const std::filesystem::path entry_path =
            resolve_package_file(manifest_path, manifest.entry.relative_path);
        const std::string entry_trace_content = read_package_file(entry_path);
        if (TileSim::Core::sha256_content(entry_trace_content) != manifest.entry.sha256) {
            throw std::invalid_argument("SHA-256 mismatch for Trace package file: " +
                                        manifest.entry.relative_path);
        }

        std::vector<std::filesystem::path> resolved_artifact_paths;
        for (const TracePackageArtifact &artifact : manifest.artifacts) {
            const std::filesystem::path resolved =
                resolve_package_file(manifest_path, artifact.relative_path);
            // Read every role exactly once.  Evidence-only artifacts used to be
            // hash-checked through the path after this loop; keeping their
            // content in the verified snapshot makes inspection and execution
            // consume the same bytes and gives the object normalizer a stable
            // input without reopening a mutable path.
            const std::string content = read_package_file(resolved);
            if (TileSim::Core::sha256_content(content) != artifact.sha256) {
                throw std::invalid_argument("SHA-256 mismatch for Trace package file: " +
                                            artifact.relative_path);
            }
            result.package.artifact_contents_by_role.emplace(artifact.semantic_role, content);
            if (artifact.usage != "evidence_only" ||
                (canonical_bridge &&
                 (artifact.semantic_role == "request" || artifact.semantic_role == "batch"))) {
                if (manifest.entry.boundary != SubsystemId::S0) {
                    if (artifact.usage != "evidence_only")
                        throw std::invalid_argument(
                            "executable Trace events require a workload entry");
                }
                const auto matches = [&](const TraceEventEvidence &evidence) {
                    return evidence.source_mode == to_string(manifest.provenance.source_mode) &&
                           evidence.source_id == manifest.provenance.source_id &&
                           evidence.calibration_level ==
                               to_string(manifest.provenance.calibration_level) &&
                           evidence.allowed_claim_scope ==
                               to_string(manifest.provenance.allowed_claim_scope);
                };
                if (artifact.usage == "execution_events") {
                    const ExecutionPartitionProgram program = parse_execution_partition_program(content);
                    for (const auto &window : program.windows) {
                        const auto &evidence = window.second.partition.evidence;
                        const std::string claim = evidence.allowed_claim_scope ==
                                                          "synthetic_consistency"
                                                      ? "exploratory"
                                                      : evidence.allowed_claim_scope;
                        if (evidence.source_mode != to_string(manifest.provenance.source_mode) ||
                            evidence.source_id != manifest.provenance.source_id ||
                            evidence.calibration_level !=
                                to_string(manifest.provenance.calibration_level) ||
                            claim != to_string(manifest.provenance.allowed_claim_scope)) {
                            throw std::invalid_argument(
                                "Tile-granularity event evidence conflicts with package provenance");
                        }
                    }
                    result.package.execution_partition_content = content;
                } else if (artifact.usage == "iteration_events") {
                    const auto parsed = parse_trace_iteration_events(content);
                    if (parsed.evidence.source_mode !=
                            to_string(manifest.provenance.source_mode) ||
                        parsed.evidence.source_id != manifest.provenance.source_id ||
                        parsed.evidence.calibration_level !=
                            to_string(manifest.provenance.calibration_level) ||
                        parsed.evidence.allowed_claim_scope !=
                            to_string(manifest.provenance.allowed_claim_scope)) {
                        throw std::invalid_argument(
                            "iteration event evidence conflicts with package provenance");
                    }
                    const JsonValue entry = JsonParser(entry_trace_content).parse();
                    if (!entry.is_object())
                        throw std::invalid_argument("iteration events require an object workload entry");
                    const auto existing = parse_runtime_replay(entry.as_object());
                    if (existing.enabled() &&
                        runtime_replay_json(existing) != runtime_replay_json(parsed.replay))
                        throw std::invalid_argument(
                            "iteration events conflict with executable runtime replay");
                    result.package.iteration_event_content = content;
                } else if (artifact.usage == "kv_events") {
                    const auto parsed = parse_trace_kv_events(content);
                    if (!matches(parsed.evidence)) {
                        throw std::invalid_argument(
                            "KV event evidence conflicts with package provenance");
                    }
                    result.package.kv_event_content = content;
                } else if (artifact.usage == "network_events") {
                    const auto parsed = parse_trace_network_events(content);
                    if (!matches(parsed.evidence)) {
                        throw std::invalid_argument(
                            "network event evidence conflicts with package provenance");
                    }
                    result.package.network_event_content = content;
                } else if (artifact.semantic_role == "request") {
                    result.package.request_semantics_bound =
                        bind_request_semantics(content, entry_trace_content, manifest);
                } else if (manifest.producer_version == "2") {
                    result.package.batch_semantics_bound =
                        bind_batch_semantics(content, entry_trace_content, manifest);
                }
            }
            for (const std::filesystem::path &existing : resolved_artifact_paths) {
                std::error_code equivalence_error;
                const bool equivalent =
                    std::filesystem::equivalent(existing, resolved, equivalence_error);
                if (equivalence_error) {
                    throw std::invalid_argument(
                        "unable to establish semantic Trace artifact file identity: " +
                        artifact.relative_path);
                }
                if (equivalent) {
                    throw std::invalid_argument(
                        "semantic Trace package artifacts must resolve to distinct files");
                }
            }
            resolved_artifact_paths.push_back(resolved);
        }

        const ScopedInMemoryTextFile entry_snapshot(entry_trace_content);
        const TraceProvenance entry_provenance =
            load_entry_provenance(manifest.entry, entry_snapshot.path());
        validate_entry_provenance(manifest.provenance, manifest.entry, entry_provenance);

        result.valid = true;
        result.package.manifest = manifest;
        result.package.manifest_path = manifest_path.string();
        result.package.entry_trace_path = entry_path.string();
        result.package.entry_trace_content = entry_trace_content;
    } catch (const std::exception &error) {
        result.valid = false;
        result.errors.push_back(error.what());
    }
    return result;
}

std::string to_json(const TracePackageLoadResult &result) {
    TracePackageObjectLoadResult objects;
    if (result.valid)
        objects = load_trace_package_objects(result.package);
    const bool valid = result.valid && objects.valid;
    std::ostringstream out;
    out << "{"
        << "\"report_kind\":\"trace_package_intake\","
        << "\"valid\":" << (valid ? "true" : "false") << ",";
    if (result.valid) {
        const TracePackageManifest &manifest = result.package.manifest;
        out << "\"schema_version\":\"" << escape_json_string(manifest.schema_version) << "\",";
        out << "\"package_id\":\"" << escape_json_string(manifest.package_id) << "\",";
        out << "\"producer\":{\"name\":\"" << escape_json_string(manifest.producer_name)
            << "\",\"version\":\"" << escape_json_string(manifest.producer_version) << "\"},";
        out << "\"experiment_id\":\"" << escape_json_string(manifest.experiment_id) << "\",";
        out << "\"physical_run_id\":\"" << escape_json_string(manifest.physical_run_id) << "\",";
        out << "\"entry_boundary\":\"" << escape_json_string(to_string(manifest.entry.boundary))
            << "\",";
        out << "\"entry_trace_kind\":\"" << escape_json_string(manifest.entry.trace_kind) << "\",";
        out << "\"entry_trace_path\":\"" << escape_json_string(result.package.entry_trace_path)
            << "\",";
        out << "\"tile_execution_events_loaded\":"
            << (result.package.execution_partition_content.empty() ? "false" : "true") << ",";
        out << "\"iteration_events_loaded\":"
            << (result.package.iteration_event_content.empty() ? "false" : "true") << ",";
        out << "\"kv_events_loaded\":"
            << (result.package.kv_event_content.empty() ? "false" : "true") << ",";
        out << "\"network_events_loaded\":"
            << (result.package.network_event_content.empty() ? "false" : "true") << ",";
        out << "\"request_semantics_bound\":"
            << (result.package.request_semantics_bound ? "true" : "false") << ",";
        out << "\"batch_semantics_bound\":"
            << (result.package.batch_semantics_bound ? "true" : "false") << ",";
        out << "\"trace_provenance\":" << TileSim::Core::to_json(manifest.provenance) << ",";
        std::vector<std::string> roles;
        for (const TracePackageArtifact &artifact : manifest.artifacts) {
            roles.push_back(artifact.semantic_role);
        }
        out << "\"semantic_roles\":" << json_string_array(roles) << ",";
        out << "\"objects\":" << TileSim::Core::to_json(objects) << ",";
    }
    std::vector<std::string> errors = result.errors;
    if (result.valid)
        errors.insert(errors.end(), objects.errors.begin(), objects.errors.end());
    out << "\"errors\":" << json_string_array(errors) << "}";
    return out.str();
}

} // namespace Core
} // namespace TileSim
