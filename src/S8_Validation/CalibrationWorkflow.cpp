#include "S8_Validation/CalibrationWorkflow.h"

#include "Core/JsonValue.h"
#include "Core/Sha256.h"
#include "Core/TextSupport.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>

namespace TileSim {
namespace S8 {

namespace {

using Core::JsonArray;
using Core::JsonObject;
using Core::JsonValue;

constexpr std::size_t kMaximumAssets = 256;
constexpr std::size_t kMaximumObservationsPerAsset = 100000;
constexpr std::size_t kMaximumTotalObservations = 1000000;
constexpr std::size_t kMaximumModelSelectionSamplesPerScope = 4096;
constexpr std::uintmax_t kMaximumCalibrationFileBytes = std::uintmax_t{64} * 1024U * 1024U;

std::string read_text(const std::filesystem::path &path) {
    std::error_code size_error;
    const std::uintmax_t size = std::filesystem::file_size(path, size_error);
    if (size_error || size > kMaximumCalibrationFileBytes) {
        throw std::invalid_argument("calibration file is missing or exceeds the 64 MiB limit: " +
                                    path.string());
    }
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        throw std::invalid_argument("unable to open file: " + path.string());
    }
    std::ostringstream buffer;
    buffer << input.rdbuf();
    if (!input.good() && !input.eof()) {
        throw std::invalid_argument("unable to read file: " + path.string());
    }
    return buffer.str();
}

const JsonValue *require_member(const JsonObject &object, const std::string &key) {
    const auto it = object.find(key);
    if (it == object.end()) {
        throw std::invalid_argument("missing required field: " + key);
    }
    return &it->second;
}

std::string require_string(const JsonObject &object, const std::string &key) {
    const JsonValue &value = *require_member(object, key);
    if (!value.is_string() || value.as_string().empty()) {
        throw std::invalid_argument("field must be a nonempty string: " + key);
    }
    return value.as_string();
}

double require_number(const JsonObject &object, const std::string &key) {
    const JsonValue &value = *require_member(object, key);
    if (!value.is_number() || !std::isfinite(value.as_number())) {
        throw std::invalid_argument("field must be a finite number: " + key);
    }
    return value.as_number();
}

void require_exact_fields(const JsonObject &object, const std::set<std::string> &allowed,
                          const std::string &path) {
    for (const auto &entry : object) {
        if (allowed.find(entry.first) == allowed.end()) {
            throw std::invalid_argument("unknown field " + path + "." + entry.first);
        }
    }
}

std::map<std::string, std::string> require_string_map(const JsonObject &object,
                                                      const std::string &key) {
    const JsonValue &value = *require_member(object, key);
    if (!value.is_object() || value.as_object().empty()) {
        throw std::invalid_argument("field must be a nonempty string map: " + key);
    }
    std::map<std::string, std::string> result;
    for (const auto &entry : value.as_object()) {
        if (entry.first.empty() || !entry.second.is_string() || entry.second.as_string().empty()) {
            throw std::invalid_argument(
                "operating-region keys and values must be nonempty strings");
        }
        result.emplace(entry.first, entry.second.as_string());
    }
    return result;
}

CalibrationAssetPurpose purpose_from_string(const std::string &value) {
    if (value == "calibration") {
        return CalibrationAssetPurpose::Calibration;
    }
    if (value == "held_out_validation") {
        return CalibrationAssetPurpose::HeldOutValidation;
    }
    throw std::invalid_argument("unknown calibration asset purpose: " + value);
}

CalibrationAssetKind kind_from_string(const std::string &value) {
    if (value == "offline_fixture") {
        return CalibrationAssetKind::OfflineFixture;
    }
    if (value == "real_measurement") {
        return CalibrationAssetKind::RealMeasurement;
    }
    throw std::invalid_argument("unknown calibration asset kind: " + value);
}

bool valid_subsystem(const std::string &value) {
    return value == "S1" || value == "S4" || value == "S5" || value == "S6" || value == "system";
}

bool valid_fit_scope(const std::string &value) {
    return value == "runtime" || value == "device" || value == "link" || value == "communication" ||
           value == "system";
}

bool valid_scope_pairing(const std::string &subsystem, const std::string &fit_scope) {
    return (subsystem == "S1" && fit_scope == "runtime") ||
           (subsystem == "S4" && fit_scope == "device") ||
           (subsystem == "S5" && fit_scope == "communication") ||
           (subsystem == "S6" && fit_scope == "link") ||
           (subsystem == "system" && fit_scope == "system");
}

bool valid_sha256(const std::string &value) {
    return value.size() == 64U && std::all_of(value.begin(), value.end(), [](const char character) {
               return (character >= '0' && character <= '9') ||
                      (character >= 'a' && character <= 'f');
           });
}

bool valid_string_map(const std::map<std::string, std::string> &values) {
    return !values.empty() && std::all_of(values.begin(), values.end(), [](const auto &entry) {
        return !entry.first.empty() && !entry.second.empty();
    });
}

std::filesystem::path resolve_asset_path(const std::filesystem::path &manifest_path,
                                         const std::string &relative_path) {
    const std::filesystem::path candidate(relative_path);
    if (candidate.empty() || candidate.is_absolute()) {
        throw std::invalid_argument("asset content_path must be relative to the manifest");
    }
    const std::filesystem::path root =
        std::filesystem::weakly_canonical(manifest_path.parent_path());
    std::filesystem::path resolved = std::filesystem::weakly_canonical(root / candidate);
    auto root_it = root.begin();
    auto resolved_it = resolved.begin();
    for (; root_it != root.end() && resolved_it != resolved.end(); ++root_it, ++resolved_it) {
        if (*root_it != *resolved_it) {
            throw std::invalid_argument("asset content_path escapes the manifest directory");
        }
    }
    if (root_it != root.end()) {
        throw std::invalid_argument("asset content_path escapes the manifest directory");
    }
    return resolved;
}

std::vector<CalibrationObservation> load_observations(const std::filesystem::path &path,
                                                      const std::string &asset_id) {
    const JsonValue root = Core::JsonParser(read_text(path)).parse();
    if (!root.is_object()) {
        throw std::invalid_argument("calibration observation root must be an object");
    }
    const JsonObject &object = root.as_object();
    require_exact_fields(object, {"schema_version", "asset_id", "observations"},
                         "observation_asset");
    if (require_string(object, "schema_version") != kCalibrationObservationSchemaVersion) {
        throw std::invalid_argument("unsupported calibration observation schema_version");
    }
    if (require_string(object, "asset_id") != asset_id) {
        throw std::invalid_argument("observation asset_id does not match manifest asset_id");
    }
    const JsonValue &observations = *require_member(object, "observations");
    if (!observations.is_array() || observations.as_array().empty() ||
        observations.as_array().size() > kMaximumObservationsPerAsset) {
        throw std::invalid_argument("observations must be a bounded nonempty array");
    }
    std::set<std::string> identities;
    std::vector<CalibrationObservation> result;
    for (const JsonValue &entry : observations.as_array()) {
        if (!entry.is_object()) {
            throw std::invalid_argument("observation entries must be objects");
        }
        const JsonObject &observation = entry.as_object();
        require_exact_fields(observation, {"observation_id", "input", "observed"}, "observation");
        CalibrationObservation parsed;
        parsed.observation_id = require_string(observation, "observation_id");
        parsed.input = require_number(observation, "input");
        parsed.observed = require_number(observation, "observed");
        if (!identities.insert(parsed.observation_id).second) {
            throw std::invalid_argument("duplicate observation_id: " + parsed.observation_id);
        }
        result.push_back(parsed);
    }
    return result;
}

std::string quote(const std::string &value) {
    return "\"" + Core::escape_json_string(value) + "\"";
}

std::string string_map_json(const std::map<std::string, std::string> &values) {
    std::ostringstream out;
    out << "{";
    std::size_t index = 0;
    for (const auto &entry : values) {
        if (index++ > 0) {
            out << ",";
        }
        out << quote(entry.first) << ":" << quote(entry.second);
    }
    out << "}";
    return out.str();
}

std::string string_vector_json(const std::vector<std::string> &values) {
    std::ostringstream out;
    out << "[";
    for (std::size_t index = 0; index < values.size(); ++index) {
        if (index > 0) {
            out << ",";
        }
        out << quote(values[index]);
    }
    out << "]";
    return out.str();
}

std::string errors_json(const std::vector<Core::ContractError> &errors) {
    std::ostringstream out;
    out << "[";
    for (std::size_t index = 0; index < errors.size(); ++index) {
        if (index > 0) {
            out << ",";
        }
        const auto &error = errors[index];
        out << "{" << "\"category\":" << quote(Core::to_string(error.category)) << ","
            << "\"code\":" << quote(error.code) << "," << "\"message\":" << quote(error.message)
            << "," << "\"field_path\":" << quote(error.field_path) << "}";
    }
    out << "]";
    return out.str();
}

struct FitCandidate {
    std::string kind;
    double slope = std::numeric_limits<double>::quiet_NaN();
    double intercept = 0.0;
    double error = std::numeric_limits<double>::infinity();
};

double predict(const FitCandidate &model, const double input) {
    return model.slope * input + model.intercept;
}

FitCandidate fit_model(const std::string &kind,
                       const std::vector<CalibrationObservation> &observations) {
    FitCandidate result;
    result.kind = kind;
    if (kind == "identity") {
        result.slope = 1.0;
        return result;
    }
    if (kind == "scale") {
        double numerator = 0.0;
        double denominator = 0.0;
        for (const auto &observation : observations) {
            numerator += observation.input * observation.observed;
            denominator += observation.input * observation.input;
        }
        if (denominator <= 0.0) {
            return result;
        }
        result.slope = numerator / denominator;
        return result;
    }
    double mean_input = 0.0;
    double mean_observed = 0.0;
    for (const auto &observation : observations) {
        mean_input += observation.input;
        mean_observed += observation.observed;
    }
    mean_input /= static_cast<double>(observations.size());
    mean_observed /= static_cast<double>(observations.size());
    double covariance = 0.0;
    double variance = 0.0;
    for (const auto &observation : observations) {
        covariance += (observation.input - mean_input) * (observation.observed - mean_observed);
        variance += (observation.input - mean_input) * (observation.input - mean_input);
    }
    if (variance <= 0.0) {
        return result;
    }
    result.slope = covariance / variance;
    result.intercept = mean_observed - result.slope * mean_input;
    return result;
}

double leave_one_out_mae(const std::string &kind,
                         const std::vector<CalibrationObservation> &observations) {
    double total = 0.0;
    for (std::size_t omitted = 0; omitted < observations.size(); ++omitted) {
        std::vector<CalibrationObservation> training;
        training.reserve(observations.size() - 1U);
        for (std::size_t index = 0; index < observations.size(); ++index) {
            if (index != omitted) {
                training.push_back(observations[index]);
            }
        }
        const FitCandidate fit = fit_model(kind, training);
        if (!std::isfinite(fit.slope) || !std::isfinite(fit.intercept)) {
            return std::numeric_limits<double>::infinity();
        }
        total +=
            std::abs(predict(fit, observations[omitted].input) - observations[omitted].observed);
    }
    return total / static_cast<double>(observations.size());
}

double leave_run_out_mae(const std::string &kind,
                         const std::vector<CalibrationObservation> &observations,
                         const std::vector<std::string> &groups) {
    const std::set<std::string> unique(groups.begin(),groups.end());
    if(groups.size()!=observations.size() || unique.size()<2 || unique.count(""))
        return std::numeric_limits<double>::infinity();
    double error=0;
    for(const auto &omitted:unique) {
        std::vector<CalibrationObservation> training;
        for(size_t i=0;i<observations.size();++i)if(groups[i]!=omitted)training.push_back(observations[i]);
        const auto fit=fit_model(kind,training);
        if(!std::isfinite(fit.slope)||!std::isfinite(fit.intercept))return std::numeric_limits<double>::infinity();
        double group_error=0;size_t count=0;
        for(size_t i=0;i<observations.size();++i)if(groups[i]==omitted) {
            group_error+=std::abs(predict(fit,observations[i].input)-observations[i].observed);++count;
        }
        error+=group_error/static_cast<double>(count);
    }
    return error/static_cast<double>(unique.size());
}

FitCandidate select_model(const std::vector<CalibrationObservation> &observations,
                          const std::vector<std::string> &groups) {
    std::vector<FitCandidate> candidates;
    for (const std::string &kind :
         {std::string("identity"), std::string("scale"), std::string("affine")}) {
        FitCandidate candidate = fit_model(kind, observations);
        candidate.error = groups.empty()?leave_one_out_mae(kind, observations):leave_run_out_mae(kind, observations, groups);
        candidates.push_back(candidate);
    }
    std::stable_sort(candidates.begin(), candidates.end(),
                     [](const FitCandidate &lhs, const FitCandidate &rhs) {
                         if (lhs.error != rhs.error) {
                             return lhs.error < rhs.error;
                         }
                         const auto rank = [](const std::string &kind) {
                             if (kind == "identity")
                                 return 0;
                             if (kind == "scale")
                                 return 1;
                             return 2;
                         };
                         return rank(lhs.kind) < rank(rhs.kind);
                     });
    FitCandidate selected = fit_model(candidates.front().kind, observations);
    selected.error = candidates.front().error;
    return selected;
}

double percentile95(std::vector<double> values) {
    if (values.empty()) {
        return 0.0;
    }
    std::sort(values.begin(), values.end());
    const std::size_t index =
        static_cast<std::size_t>(std::ceil(0.95 * static_cast<double>(values.size()))) - 1U;
    return values[std::min(index, values.size() - 1U)];
}

void append_error(CalibrationWorkflowReport &report, const std::string &code,
                  const std::string &message, const std::string &path) {
    Core::ContractError error;
    error.category = Core::ErrorCategory::ContractViolation;
    error.code = code;
    error.message = message;
    error.field_path = path;
    report.errors.push_back(error);
}

std::string scope_key(const CalibrationAsset &asset) {
    return asset.subsystem + ":" + asset.fit_scope;
}

void bind_run_source(const std::filesystem::path &manifest_path, CalibrationAsset &asset) {
    const auto path=resolve_asset_path(manifest_path,asset.raw_run_source_path);
    if(!valid_sha256(asset.raw_run_source_sha256) || sha256_file(path.string())!=asset.raw_run_source_sha256)
        throw std::invalid_argument("CALIBRATION_RAW_RUN_SOURCE_DIGEST_MISMATCH");
    const auto source=Core::JsonParser(read_text(path)).parse().as_object();
    const auto group=require_string(source,"physical_run_id");
    if(require_string(source,"source_mode")!=Core::to_string(asset.source_mode) ||
       !source.count("complete") || !source.at("complete").is_bool() || !source.at("complete").as_bool())
        throw std::invalid_argument("CALIBRATION_RAW_RUN_SOURCE_INCOMPLETE");
    if(group.size()>512 || std::any_of(group.begin(),group.end(),[](unsigned char c){return c<32||c==127;}) ||
       (!asset.raw_run_group.empty() && group!=asset.raw_run_group))
        throw std::invalid_argument("CALIBRATION_RAW_RUN_SOURCE_IDENTITY_MISMATCH");
    asset.raw_run_group=group;
}

bool observations_match(const std::vector<CalibrationObservation> &lhs,
                        const std::vector<CalibrationObservation> &rhs) {
    if (lhs.size() != rhs.size()) {
        return false;
    }
    for (std::size_t index = 0; index < lhs.size(); ++index) {
        if (lhs[index].observation_id != rhs[index].observation_id ||
            lhs[index].input != rhs[index].input || lhs[index].observed != rhs[index].observed) {
            return false;
        }
    }
    return true;
}

bool assets_match(const CalibrationAsset &lhs, const CalibrationAsset &rhs) {
    return lhs.asset_id == rhs.asset_id && lhs.subsystem == rhs.subsystem &&
           lhs.fit_scope == rhs.fit_scope && lhs.purpose == rhs.purpose && lhs.kind == rhs.kind &&
           lhs.source_mode == rhs.source_mode && lhs.version == rhs.version &&
           lhs.content_path == rhs.content_path && lhs.sha256 == rhs.sha256 &&
           lhs.raw_run_group == rhs.raw_run_group &&
           lhs.raw_run_source_path == rhs.raw_run_source_path && lhs.raw_run_source_sha256 == rhs.raw_run_source_sha256 &&
           lhs.input_unit == rhs.input_unit && lhs.observed_unit == rhs.observed_unit &&
           lhs.operating_region == rhs.operating_region && lhs.license_spdx == rhs.license_spdx &&
           lhs.collection_adapter == rhs.collection_adapter &&
           lhs.relative_error_budget == rhs.relative_error_budget &&
           observations_match(lhs.observations, rhs.observations);
}

bool matches_registered_manifest(const CalibrationAssetManifest &manifest,
                                 std::string &failure_detail) {
    if (manifest.manifest_path.empty()) {
        failure_detail = "calibration claims require a registered manifest path";
        return false;
    }
    const CalibrationAssetLoadResult registered =
        load_calibration_asset_manifest(manifest.manifest_path);
    if (!registered.result.succeeded()) {
        failure_detail = "registered real-measurement manifest could not be revalidated";
        return false;
    }
    if (manifest.schema_version != registered.manifest.schema_version ||
        manifest.manifest_id != registered.manifest.manifest_id ||
        manifest.assets.size() != registered.manifest.assets.size()) {
        failure_detail = "in-memory calibration manifest differs from the registered asset set";
        return false;
    }
    for (std::size_t index = 0; index < manifest.assets.size(); ++index) {
        if (!assets_match(manifest.assets[index], registered.manifest.assets[index])) {
            failure_detail = "in-memory calibration asset differs from its hash-bound registration";
            return false;
        }
    }
    return true;
}

} // namespace

std::string to_string(const CalibrationAssetPurpose purpose) {
    return purpose == CalibrationAssetPurpose::Calibration ? "calibration" : "held_out_validation";
}

std::string to_string(const CalibrationAssetKind kind) {
    return kind == CalibrationAssetKind::OfflineFixture ? "offline_fixture" : "real_measurement";
}

// Keep the original validation API for existing clients.
std::string sha256_content(const std::string &content) {
    return Core::sha256_content(content);
}

std::string sha256_file(const std::string &path) {
    return Core::sha256_file(path);
}

CalibrationAssetLoadResult load_calibration_asset_manifest(const std::string &path) noexcept {
    CalibrationAssetLoadResult loaded;
    loaded.result = Core::contract_fail_closed(Core::ErrorCategory::InvalidInput,
                                               "CALIBRATION_MANIFEST_NOT_LOADED",
                                               "calibration asset manifest was not loaded", path);
    try {
        const std::filesystem::path manifest_path = std::filesystem::weakly_canonical(path);
        const JsonValue root = Core::JsonParser(read_text(manifest_path)).parse();
        if (!root.is_object()) {
            throw std::invalid_argument("calibration asset manifest root must be an object");
        }
        const JsonObject &object = root.as_object();
        require_exact_fields(object, {"schema_version", "manifest_id", "assets"}, "manifest");
        CalibrationAssetManifest manifest;
        manifest.schema_version = require_string(object, "schema_version");
        if (manifest.schema_version != kCalibrationAssetManifestSchemaVersion) {
            throw std::invalid_argument("unsupported calibration asset manifest schema_version");
        }
        manifest.manifest_id = require_string(object, "manifest_id");
        manifest.manifest_path = manifest_path.generic_string();
        const JsonValue &assets = *require_member(object, "assets");
        if (!assets.is_array() || assets.as_array().empty() ||
            assets.as_array().size() > kMaximumAssets) {
            throw std::invalid_argument("assets must be a bounded nonempty array");
        }

        std::set<std::string> asset_ids;
        std::map<std::string, CalibrationAssetPurpose> hash_purposes;
        std::map<std::string, CalibrationAssetPurpose> run_purposes;
        std::size_t total_observations = 0;
        for (const JsonValue &entry : assets.as_array()) {
            if (!entry.is_object()) {
                throw std::invalid_argument("asset entries must be objects");
            }
            const JsonObject &asset_object = entry.as_object();
            require_exact_fields(asset_object,
                                 {"asset_id", "subsystem", "fit_scope", "purpose", "kind",
                                  "source_mode", "version", "content_path", "sha256", "input_unit",
                                  "observed_unit", "operating_region", "license_spdx",
                                  "collection_adapter", "relative_error_budget", "raw_run_group", "raw_run_source"},
                                 "asset");
            CalibrationAsset asset;
            asset.asset_id = require_string(asset_object, "asset_id");
            if (!asset_ids.insert(asset.asset_id).second) {
                throw std::invalid_argument("duplicate calibration asset_id: " + asset.asset_id);
            }
            asset.subsystem = require_string(asset_object, "subsystem");
            asset.fit_scope = require_string(asset_object, "fit_scope");
            if (!valid_subsystem(asset.subsystem) || !valid_fit_scope(asset.fit_scope) ||
                !valid_scope_pairing(asset.subsystem, asset.fit_scope)) {
                throw std::invalid_argument("unsupported subsystem or fit_scope for asset " +
                                            asset.asset_id);
            }
            asset.purpose = purpose_from_string(require_string(asset_object, "purpose"));
            asset.kind = kind_from_string(require_string(asset_object, "kind"));
            asset.source_mode =
                Core::trace_source_mode_from_string(require_string(asset_object, "source_mode"));
            if (asset.source_mode == Core::TraceSourceMode::Unknown) {
                throw std::invalid_argument("unknown source_mode for asset " + asset.asset_id);
            }
            if (asset.kind == CalibrationAssetKind::RealMeasurement &&
                asset.source_mode != Core::TraceSourceMode::RealTrace) {
                throw std::invalid_argument(
                    "real_measurement assets require real_trace source_mode");
            }
            if (asset.kind == CalibrationAssetKind::OfflineFixture &&
                asset.source_mode == Core::TraceSourceMode::RealTrace) {
                throw std::invalid_argument(
                    "offline_fixture assets cannot claim real_trace source_mode");
            }
            asset.version = require_string(asset_object, "version");
            asset.content_path = require_string(asset_object, "content_path");
            if(asset_object.count("raw_run_group")) {
                asset.raw_run_group=require_string(asset_object,"raw_run_group");
                if(asset.raw_run_group.size()>512 || std::any_of(asset.raw_run_group.begin(),asset.raw_run_group.end(),[](unsigned char c){return c<32 || c==127;}))
                    throw std::invalid_argument("CALIBRATION_RAW_RUN_GROUP_INVALID");
            }
            if(asset_object.count("raw_run_source")) {
                const auto &source=asset_object.at("raw_run_source").as_object();
                require_exact_fields(source,{"content_path","sha256"},"raw_run_source");
                asset.raw_run_source_path=require_string(source,"content_path");
                asset.raw_run_source_sha256=require_string(source,"sha256");
                bind_run_source(manifest_path,asset);
            }
            asset.sha256 = require_string(asset_object, "sha256");
            if (!valid_sha256(asset.sha256)) {
                throw std::invalid_argument(
                    "asset sha256 must be 64 lowercase hexadecimal characters");
            }
            asset.input_unit = require_string(asset_object, "input_unit");
            asset.observed_unit = require_string(asset_object, "observed_unit");
            asset.operating_region = require_string_map(asset_object, "operating_region");
            if(asset.operating_region.count("raw_run_group") || asset.operating_region.count("physical_run_id"))
                throw std::invalid_argument("CALIBRATION_RUN_ID_NOT_OPERATING_CONDITION: use pinned raw_run_source and raw_run_group");
            asset.license_spdx = require_string(asset_object, "license_spdx");
            asset.collection_adapter = require_string(asset_object, "collection_adapter");
            asset.relative_error_budget = require_number(asset_object, "relative_error_budget");
            if (asset.relative_error_budget < 0.0 || asset.relative_error_budget > 1.0) {
                throw std::invalid_argument("relative_error_budget must be in [0, 1]");
            }
            const auto hash_it = hash_purposes.find(asset.sha256);
            if (hash_it != hash_purposes.end() && hash_it->second != asset.purpose) {
                throw std::invalid_argument(
                    "one content hash cannot be used for calibration and held-out validation");
            }
            hash_purposes[asset.sha256] = asset.purpose;
            if(!asset.raw_run_group.empty()) {
                const auto old=run_purposes.find(asset.raw_run_group);
                if(old!=run_purposes.end() && old->second!=asset.purpose)
                    throw std::invalid_argument("CALIBRATION_RAW_RUN_CROSS_PURPOSE: one raw run cannot serve calibration and held-out validation");
                run_purposes[asset.raw_run_group]=asset.purpose;
            }

            const std::filesystem::path content_path =
                resolve_asset_path(manifest_path, asset.content_path);
            const std::string actual_hash = sha256_file(content_path.string());
            if (actual_hash != asset.sha256) {
                throw std::invalid_argument("SHA-256 mismatch for asset " + asset.asset_id);
            }
            asset.observations = load_observations(content_path, asset.asset_id);
            if (asset.observations.size() > kMaximumTotalObservations - total_observations) {
                throw std::invalid_argument(
                    "calibration manifest exceeds the aggregate observation limit");
            }
            total_observations += asset.observations.size();
            manifest.assets.push_back(std::move(asset));
        }
        loaded.manifest = std::move(manifest);
        loaded.result = Core::contract_success();
    } catch (const std::exception &error) {
        loaded.result = Core::contract_fail_closed(
            Core::ErrorCategory::InvalidInput, "CALIBRATION_MANIFEST_INVALID", error.what(), path);
    }
    return loaded;
}

CalibrationWorkflowReport run_calibration_workflow(const CalibrationAssetManifest &manifest) {
    CalibrationWorkflowReport report;
    report.report_id = manifest.manifest_id + "::calibration-workflow";
    report.manifest_id = manifest.manifest_id;
    report.status = "failed";
    report.evidence_tier = "unavailable";
    report.allowed_claim_scope = "none";
    if (manifest.schema_version != kCalibrationAssetManifestSchemaVersion ||
        manifest.manifest_id.empty()) {
        append_error(
            report, "CALIBRATION_MANIFEST_IDENTITY_INVALID",
            "in-memory calibration manifests require the supported schema and a nonempty identity",
            "schema_version/manifest_id");
        return report;
    }
    if (manifest.assets.empty()) {
        append_error(report, "CALIBRATION_ASSETS_EMPTY", "calibration manifest has no assets",
                     "assets");
        return report;
    }
    if (manifest.assets.size() > kMaximumAssets) {
        append_error(report, "CALIBRATION_ASSET_LIMIT_EXCEEDED",
                     "calibration manifest exceeds the maximum asset count", "assets");
        return report;
    }

    std::set<std::string> asset_ids;
    std::map<std::string, CalibrationAssetPurpose> hash_purposes;
    std::map<std::string, CalibrationAssetPurpose> observation_purposes;
    std::map<std::string, CalibrationAssetPurpose> run_purposes;
    bool has_real_measurement_lane = false;
    bool has_non_real_measurement_lane = false;
    std::size_t total_observations = 0;
    for (const auto &asset : manifest.assets) {
        if (asset.asset_id.empty() || !asset_ids.insert(asset.asset_id).second ||
            !valid_subsystem(asset.subsystem) || !valid_fit_scope(asset.fit_scope) ||
            !valid_scope_pairing(asset.subsystem, asset.fit_scope) || asset.version.empty() ||
            asset.content_path.empty() || !valid_sha256(asset.sha256) || asset.input_unit.empty() ||
            asset.raw_run_group.size()>512 ||
            std::any_of(asset.raw_run_group.begin(),asset.raw_run_group.end(),[](unsigned char c){return c<32 || c==127;}) ||
            asset.observed_unit.empty() || !valid_string_map(asset.operating_region) ||
            asset.operating_region.count("raw_run_group") || asset.operating_region.count("physical_run_id") ||
            asset.license_spdx.empty() || asset.collection_adapter.empty() ||
            !std::isfinite(asset.relative_error_budget) || asset.relative_error_budget < 0.0 ||
            asset.relative_error_budget > 1.0) {
            append_error(
                report, "CALIBRATION_ASSET_INVALID",
                "in-memory calibration assets must preserve the validated manifest contract",
                "assets." + asset.asset_id);
            return report;
        }
        const bool real_measurement_lane = asset.kind == CalibrationAssetKind::RealMeasurement &&
                                           asset.source_mode == Core::TraceSourceMode::RealTrace;
        has_real_measurement_lane = has_real_measurement_lane || real_measurement_lane;
        has_non_real_measurement_lane = has_non_real_measurement_lane || !real_measurement_lane;
        if (real_measurement_lane && asset.collection_adapter.rfind("offline_", 0U) == 0U) {
            append_error(report, "REAL_CALIBRATION_ADAPTER_INVALID",
                         "real-measurement assets cannot use an offline collection adapter",
                         "assets." + asset.asset_id + ".collection_adapter");
            return report;
        }
        if ((asset.kind == CalibrationAssetKind::RealMeasurement &&
             asset.source_mode != Core::TraceSourceMode::RealTrace) ||
            (asset.kind == CalibrationAssetKind::OfflineFixture &&
             asset.source_mode == Core::TraceSourceMode::RealTrace)) {
            append_error(report, "CALIBRATION_ASSET_PROVENANCE_INVALID",
                         "asset kind and source mode are incompatible",
                         "assets." + asset.asset_id + ".source_mode");
            return report;
        }
        if (asset.observations.empty() ||
            asset.observations.size() > kMaximumObservationsPerAsset) {
            append_error(report, "CALIBRATION_OBSERVATION_LIMIT_INVALID",
                         "each asset requires a bounded nonempty observation set",
                         "assets." + asset.asset_id + ".observations");
            return report;
        }
        if (asset.observations.size() > kMaximumTotalObservations - total_observations) {
            append_error(report, "CALIBRATION_TOTAL_OBSERVATION_LIMIT_EXCEEDED",
                         "calibration manifest exceeds the aggregate observation limit", "assets");
            return report;
        }
        total_observations += asset.observations.size();
        std::set<std::string> observation_ids;
        for (const auto &observation : asset.observations) {
            if (observation.observation_id.empty() ||
                !observation_ids.insert(observation.observation_id).second ||
                !std::isfinite(observation.input) || !std::isfinite(observation.observed)) {
                append_error(report, "CALIBRATION_OBSERVATION_INVALID",
                             "observation identities must be unique and values finite",
                             "assets." + asset.asset_id + ".observations");
                return report;
            }
            const std::string observation_key = scope_key(asset) + ":" + observation.observation_id;
            const auto prior = observation_purposes.find(observation_key);
            if (prior != observation_purposes.end()) {
                const bool crosses_purposes = prior->second != asset.purpose;
                append_error(
                    report,
                    crosses_purposes ? "CALIBRATION_PURPOSE_ISOLATION_VIOLATION"
                                     : "CALIBRATION_OBSERVATION_ID_DUPLICATE",
                    crosses_purposes
                        ? "one observation identity cannot serve calibration and held-out purposes"
                        : "observation identities must be unique within a fit scope",
                    "assets." + asset.asset_id + ".observations." + observation.observation_id);
                return report;
            }
            observation_purposes.emplace(observation_key, asset.purpose);
        }
        const auto hash_it = hash_purposes.find(asset.sha256);
        if (hash_it != hash_purposes.end() && hash_it->second != asset.purpose) {
            append_error(report, "CALIBRATION_PURPOSE_ISOLATION_VIOLATION",
                         "one content hash cannot serve calibration and held-out purposes",
                         "assets." + asset.asset_id + ".sha256");
            return report;
        }
        hash_purposes[asset.sha256] = asset.purpose;
        if(!asset.raw_run_group.empty()) {
            const auto old=run_purposes.find(asset.raw_run_group);
            if(old!=run_purposes.end() && old->second!=asset.purpose) {
                append_error(report,"CALIBRATION_RAW_RUN_CROSS_PURPOSE",
                    "one raw run cannot serve calibration and held-out validation, even across files/scopes",
                    "assets."+asset.asset_id+".raw_run_group");
                return report;
            }
            run_purposes[asset.raw_run_group]=asset.purpose;
        }
    }
    if (has_real_measurement_lane && has_non_real_measurement_lane) {
        append_error(report, "CALIBRATION_EVIDENCE_LANES_MIXED",
                     "real-measurement and fixture evidence cannot share one workflow report",
                     "assets");
        return report;
    }

    bool all_real = true;
    std::map<std::string, std::vector<const CalibrationAsset *>> grouped;
    for (const auto &asset : manifest.assets) {
        grouped[scope_key(asset)].push_back(&asset);
        all_real = all_real && asset.kind == CalibrationAssetKind::RealMeasurement &&
                   asset.source_mode == Core::TraceSourceMode::RealTrace &&
                   asset.collection_adapter != "offline_fixture_v1";
    }
    std::string registration_failure;
    if (!matches_registered_manifest(manifest, registration_failure)) {
        append_error(report,
                     all_real ? "REAL_CALIBRATION_ASSETS_UNVERIFIED"
                              : "CALIBRATION_ASSETS_UNVERIFIED",
                     registration_failure, "manifest_path");
    }
    if (all_real) {
        append_error(
            report, "REAL_CALIBRATION_COLLECTOR_ATTESTATION_UNAVAILABLE",
            "manifest metadata and content hashes do not prove that a trusted real-hardware "
            "collector ran; an authenticated collection receipt or trusted collector registry "
            "is required before granting a real-validation tier",
            "assets.collection_adapter");
    }

    if(all_real) {
        if(std::any_of(manifest.assets.begin(),manifest.assets.end(),[](const auto &asset){return asset.raw_run_group.empty() || asset.raw_run_source_path.empty() || !valid_sha256(asset.raw_run_source_sha256);}))
            append_error(report,"CALIBRATION_RAW_RUN_SOURCE_REQUIRED",
                "real measurements require pinned original records with physical_run_id; declared strings are not proof","assets.raw_run_source");
        // The collector authentication gate above is intentionally still closed.
        // Never fit real or held-out labels before its provenance is qualified.
        report.evidence_tier="real_trace_incomplete";report.allowed_claim_scope="none_until_validation_passes";
        return report;
    }

    for (const auto &group : grouped) {
        const CalibrationAsset &reference = *group.second.front();
        CalibrationScopeReport scope;
        scope.subsystem = reference.subsystem;
        scope.fit_scope = reference.fit_scope;
        scope.input_unit = reference.input_unit;
        scope.observed_unit = reference.observed_unit;
        scope.operating_region = reference.operating_region;
        scope.relative_error_budget = reference.relative_error_budget;
        std::vector<CalibrationObservation> calibration;
        std::vector<CalibrationObservation> held_out;
        std::vector<std::string> calibration_groups;
        std::set<std::string> calibration_runs,held_out_runs;
        const bool grouped_runs=std::any_of(group.second.begin(),group.second.end(),[](const auto *asset){return !asset->raw_run_group.empty();});
        bool compatible = true;
        for (const CalibrationAsset *asset : group.second) {
            if(grouped_runs && asset->raw_run_group.empty()) {
                append_error(report,"CALIBRATION_RAW_RUN_GROUP_COVERAGE_REQUIRED",
                    "all assets in a grouped scope require raw-run identity",group.first);
                compatible=false;continue;
            }
            if (asset->input_unit != scope.input_unit ||
                asset->observed_unit != scope.observed_unit ||
                asset->operating_region != scope.operating_region ||
                asset->relative_error_budget != scope.relative_error_budget) {
                append_error(
                    report, "CALIBRATION_SCOPE_INCOMPATIBLE",
                    "units, operating region, and error budget must match within one scope",
                    group.first);
                compatible = false;
                continue;
            }
            if (asset->purpose == CalibrationAssetPurpose::Calibration) {
                scope.calibration_asset_ids.push_back(asset->asset_id);
                scope.calibration_asset_sha256.push_back(asset->sha256);
                calibration.insert(calibration.end(), asset->observations.begin(),
                                   asset->observations.end());
                if(grouped_runs) {
                    calibration_groups.insert(calibration_groups.end(),asset->observations.size(),asset->raw_run_group);
                    calibration_runs.insert(asset->raw_run_group);
                }
            } else {
                scope.held_out_asset_ids.push_back(asset->asset_id);
                scope.held_out_asset_sha256.push_back(asset->sha256);
                held_out.insert(held_out.end(), asset->observations.begin(),
                                asset->observations.end());
                if(grouped_runs)held_out_runs.insert(asset->raw_run_group);
            }
        }
        if (!compatible) {
            continue;
        }
        scope.calibration_sample_count = static_cast<uint64_t>(calibration.size());
        scope.held_out_sample_count = static_cast<uint64_t>(held_out.size());
        if (calibration.size() < 3U) {
            append_error(report, "CALIBRATION_SAMPLES_INSUFFICIENT",
                         "at least three calibration observations are required for model selection",
                         group.first);
            continue;
        }
        if (calibration.size() > kMaximumModelSelectionSamplesPerScope) {
            append_error(
                report, "CALIBRATION_MODEL_SELECTION_BUDGET_EXCEEDED",
                "calibration samples exceed the bounded leave-one-out model-selection budget",
                group.first);
            continue;
        }
        if (held_out.empty()) {
            append_error(report, "HELD_OUT_SAMPLES_MISSING",
                         "each fit scope requires purpose-isolated held-out observations",
                         group.first);
            continue;
        }

        if(grouped_runs && calibration_runs.size()<2) {
            append_error(report,"CALIBRATION_RAW_RUN_GROUPS_INSUFFICIENT",
                "model selection requires at least two calibration runs, never record-wise folds of one run",group.first);
            continue;
        }
        scope.calibration_run_groups.assign(calibration_runs.begin(),calibration_runs.end());
        scope.held_out_run_groups.assign(held_out_runs.begin(),held_out_runs.end());
        const FitCandidate selected = select_model(calibration,calibration_groups);
        if (!std::isfinite(selected.error) || !std::isfinite(selected.slope) ||
            !std::isfinite(selected.intercept)) {
            append_error(report, "CALIBRATION_MODEL_SELECTION_FAILED",
                         "no finite calibration model could be selected", group.first);
            continue;
        }
        scope.selected_model.model_kind = selected.kind;
        scope.selected_model.slope = selected.slope;
        scope.selected_model.intercept = selected.intercept;
        scope.selected_model.selection_mae = selected.error;
        std::vector<double> relative_errors;
        double absolute_error_total = 0.0;
        bool held_out_metrics_finite = true;
        for (const auto &observation : held_out) {
            const double prediction = predict(selected, observation.input);
            const double absolute_error = std::abs(prediction - observation.observed);
            const double denominator = std::max(std::abs(observation.observed), 1e-12);
            const double relative_error = absolute_error / denominator;
            const double next_absolute_error_total = absolute_error_total + absolute_error;
            if (!std::isfinite(prediction) || !std::isfinite(absolute_error) ||
                !std::isfinite(relative_error) || !std::isfinite(next_absolute_error_total)) {
                held_out_metrics_finite = false;
                break;
            }
            absolute_error_total = next_absolute_error_total;
            relative_errors.push_back(relative_error);
        }
        if (!held_out_metrics_finite) {
            append_error(report, "HELD_OUT_DERIVED_METRIC_NOT_FINITE",
                         "held-out prediction or error aggregation exceeded the finite range",
                         group.first);
            continue;
        }
        const double held_out_mae = absolute_error_total / static_cast<double>(held_out.size());
        const double held_out_p95_relative_error = percentile95(relative_errors);
        const double held_out_max_relative_error =
            *std::max_element(relative_errors.begin(), relative_errors.end());
        if (!std::isfinite(held_out_mae) || !std::isfinite(held_out_p95_relative_error) ||
            !std::isfinite(held_out_max_relative_error)) {
            append_error(report, "HELD_OUT_DERIVED_METRIC_NOT_FINITE",
                         "held-out summary metrics exceeded the finite range", group.first);
            continue;
        }
        scope.held_out_mae = held_out_mae;
        scope.held_out_p95_relative_error = held_out_p95_relative_error;
        scope.held_out_max_relative_error = held_out_max_relative_error;
        scope.error_budget_passed =
            scope.held_out_p95_relative_error <= scope.relative_error_budget;
        if (!scope.error_budget_passed) {
            append_error(report, "HELD_OUT_ERROR_BUDGET_EXCEEDED",
                         "held-out P95 relative error exceeds the registered budget", group.first);
        }
        report.scopes.push_back(std::move(scope));
    }

    report.status =
        report.errors.empty() && report.scopes.size() == grouped.size() ? "passed" : "failed";
    if (all_real) {
        report.evidence_tier = "real_trace_incomplete";
        report.allowed_claim_scope = "none_until_validation_passes";
    } else {
        report.evidence_tier = "offline_fixture_consistency";
        report.allowed_claim_scope = "workflow_consistency_only";
    }
    return report;
}

std::string to_json(const CalibrationAssetManifest &manifest) {
    std::ostringstream out;
    out << std::setprecision(17);
    out << "{" << "\"schema_version\":" << quote(manifest.schema_version) << ","
        << "\"manifest_id\":" << quote(manifest.manifest_id) << ","
        << "\"manifest_path\":" << quote(manifest.manifest_path) << "," << "\"assets\":[";
    for (std::size_t index = 0; index < manifest.assets.size(); ++index) {
        if (index > 0) {
            out << ",";
        }
        const auto &asset = manifest.assets[index];
        out << "{";
        if(!asset.raw_run_group.empty())out<<"\"raw_run_group\":"<<quote(asset.raw_run_group)<<',';
        if(!asset.raw_run_source_path.empty())out<<"\"raw_run_source\":{\"content_path\":"<<quote(asset.raw_run_source_path)<<",\"sha256\":"<<quote(asset.raw_run_source_sha256)<<"},";
        out << "\"asset_id\":" << quote(asset.asset_id) << ","
            << "\"subsystem\":" << quote(asset.subsystem) << ","
            << "\"fit_scope\":" << quote(asset.fit_scope) << ","
            << "\"purpose\":" << quote(to_string(asset.purpose)) << ","
            << "\"kind\":" << quote(to_string(asset.kind)) << ","
            << "\"source_mode\":" << quote(Core::to_string(asset.source_mode)) << ","
            << "\"version\":" << quote(asset.version) << ","
            << "\"content_path\":" << quote(asset.content_path) << ","
            << "\"sha256\":" << quote(asset.sha256) << ","
            << "\"input_unit\":" << quote(asset.input_unit) << ","
            << "\"observed_unit\":" << quote(asset.observed_unit) << ","
            << "\"operating_region\":" << string_map_json(asset.operating_region) << ","
            << "\"license_spdx\":" << quote(asset.license_spdx) << ","
            << "\"collection_adapter\":" << quote(asset.collection_adapter) << ","
            << "\"relative_error_budget\":" << asset.relative_error_budget << ","
            << "\"observation_count\":" << asset.observations.size() << "}";
    }
    out << "]}";
    return out.str();
}

std::string to_json(const CalibrationWorkflowReport &report) {
    std::ostringstream out;
    out << std::setprecision(17);
    out << "{" << "\"schema_version\":" << quote(report.schema_version) << ","
        << "\"report_id\":" << quote(report.report_id) << ","
        << "\"manifest_id\":" << quote(report.manifest_id) << ","
        << "\"status\":" << quote(report.status) << ","
        << "\"evidence_tier\":" << quote(report.evidence_tier) << ","
        << "\"allowed_claim_scope\":" << quote(report.allowed_claim_scope) << "," << "\"scopes\":[";
    for (std::size_t index = 0; index < report.scopes.size(); ++index) {
        if (index > 0) {
            out << ",";
        }
        const auto &scope = report.scopes[index];
        out << "{";
        if(!scope.calibration_run_groups.empty())
            out<<"\"model_selection_unit\":\"raw_run_group_balanced_mae\",\"calibration_run_groups\":"<<string_vector_json(scope.calibration_run_groups)
               <<",\"held_out_run_groups\":"<<string_vector_json(scope.held_out_run_groups)<<',';
        out << "\"subsystem\":" << quote(scope.subsystem) << ","
            << "\"fit_scope\":" << quote(scope.fit_scope) << ","
            << "\"input_unit\":" << quote(scope.input_unit) << ","
            << "\"observed_unit\":" << quote(scope.observed_unit) << ","
            << "\"operating_region\":" << string_map_json(scope.operating_region) << ","
            << "\"calibration_sample_count\":" << scope.calibration_sample_count << ","
            << "\"held_out_sample_count\":" << scope.held_out_sample_count << ","
            << "\"selected_model\":{" << "\"model_kind\":" << quote(scope.selected_model.model_kind)
            << "," << "\"slope\":" << scope.selected_model.slope << ","
            << "\"intercept\":" << scope.selected_model.intercept << ","
            << "\"selection_mae\":" << scope.selected_model.selection_mae << "},"
            << "\"held_out_mae\":" << scope.held_out_mae << ","
            << "\"held_out_p95_relative_error\":" << scope.held_out_p95_relative_error << ","
            << "\"held_out_max_relative_error\":" << scope.held_out_max_relative_error << ","
            << "\"relative_error_budget\":" << scope.relative_error_budget << ","
            << "\"error_budget_passed\":" << (scope.error_budget_passed ? "true" : "false") << ","
            << "\"calibration_asset_ids\":" << string_vector_json(scope.calibration_asset_ids)
            << ","
            << "\"calibration_asset_sha256\":" << string_vector_json(scope.calibration_asset_sha256)
            << "," << "\"held_out_asset_ids\":" << string_vector_json(scope.held_out_asset_ids)
            << ","
            << "\"held_out_asset_sha256\":" << string_vector_json(scope.held_out_asset_sha256)
            << "}";
    }
    out << "]," << "\"errors\":" << errors_json(report.errors) << "}";
    return out.str();
}

} // namespace S8
} // namespace TileSim
