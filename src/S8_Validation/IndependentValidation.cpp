#include "S8_Validation/IndependentValidation.h"

#include "Core/JsonValue.h"
#include "Core/TextSupport.h"
#include "Core/WindTunnel.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <limits>
#include <numeric>
#include <set>
#include <sstream>
#include <utility>

namespace TileSim {
namespace S8 {

namespace {

std::string quote(const std::string &value) {
    return "\"" + Core::escape_json_string(value) + "\"";
}

std::string number(const double value) {
    if (!std::isfinite(value))
        return "null";
    std::ostringstream out;
    out.precision(17);
    out << value;
    return out.str();
}

void add_error(Core::ContractResult &result, IndependentValidationReport &report,
               const std::string &code, const std::string &message, const std::string &path = "") {
    Core::ContractError error;
    error.category = Core::ErrorCategory::ContractViolation;
    error.code = code;
    error.message = message;
    error.field_path = path;
    result.errors.push_back(error);
    report.errors.push_back(code + ":" + message);
}

void add_manifest_error(Core::ContractResult &result, const std::string &code,
                        const std::string &message, const std::string &path) {
    Core::ContractError error;
    error.category = Core::ErrorCategory::InvalidInput;
    error.code = code;
    error.message = message;
    error.field_path = path;
    result.errors.push_back(error);
}

bool nonempty(const std::string &value) {
    return !value.empty();
}

bool valid_budget(const double value) {
    return std::isfinite(value) && value >= 0.0 && value <= 1.0;
}

bool valid_layer(const std::string &value) {
    static const std::set<std::string> layers = {"device",   "collective",      "network",
                                                 "kv_cache", "runtime",         "request/system",
                                                 "overlap",  "synchronization", "feedback"};
    return layers.find(value) != layers.end();
}

bool valid_sha256(const std::string &value) {
    return value.size() == 64U && std::all_of(value.begin(), value.end(), [](const char character) {
               return (character >= '0' && character <= '9') ||
                      (character >= 'a' && character <= 'f');
           });
}

std::string map_canonical(const std::map<std::string, std::string> &values) {
    std::ostringstream out;
    out << "{";
    bool first = true;
    for (const auto &entry : values) {
        if (!first)
            out << ',';
        first = false;
        out << entry.first.size() << ':' << entry.first << entry.second.size() << ':'
            << entry.second;
    }
    out << "}";
    return out.str();
}

std::string uint_map_canonical(const std::map<std::string, std::uint64_t> &values) {
    std::ostringstream out;
    out << "{";
    for (const auto &entry : values)
        out << entry.first.size() << ':' << entry.first << entry.second << ';';
    out << "}";
    return out.str();
}

std::vector<std::pair<std::string, std::string>>
sorted_asset_pairs(const std::vector<std::string> &ids, const std::vector<std::string> &sha256) {
    std::vector<std::pair<std::string, std::string>> pairs;
    const auto count = std::min(ids.size(), sha256.size());
    pairs.reserve(count);
    for (std::size_t index = 0; index < count; ++index)
        pairs.emplace_back(ids[index], sha256[index]);
    std::sort(pairs.begin(), pairs.end());
    return pairs;
}

std::string asset_pairs_canonical(const std::vector<std::string> &ids,
                                  const std::vector<std::string> &sha256) {
    std::ostringstream out;
    out << ids.size() << ':' << sha256.size() << ':';
    for (const auto &pair : sorted_asset_pairs(ids, sha256))
        out << pair.first.size() << ':' << pair.first << pair.second.size() << ':' << pair.second;
    return out.str();
}

std::string sample_key_canonical(const IndependentValidationSampleKey &key) {
    std::ostringstream out;
    auto append = [&out](const std::string &value) { out << value.size() << ':' << value; };
    append(key.scenario_id);
    append(key.subject_id);
    append(key.hardware_scope);
    append(key.metric_kind);
    append(key.unit);
    append(key.lane);
    append(key.profile_id);
    append(map_canonical(key.operating_region));
    out << key.percentile << ';';
    return out.str();
}

std::string metric_group_key(const IndependentValidationSampleKey &key) {
    std::ostringstream out;
    auto append = [&out](const std::string &value) { out << value.size() << ':' << value; };
    append(key.metric_kind);
    append(key.hardware_scope);
    append(key.unit);
    append(key.lane);
    append(key.profile_id);
    append(map_canonical(key.operating_region));
    out << key.percentile << ';';
    return out.str();
}

std::string sample_match_identity(const IndependentValidationSampleKey &key,
                                  const std::string &observation_id) {
    std::ostringstream out;
    out << sample_key_canonical(key) << observation_id.size() << ':' << observation_id;
    return sha256_content(out.str());
}

bool same_provenance(const Core::TraceProvenance &lhs, const Core::TraceProvenance &rhs) {
    return lhs.source_mode == rhs.source_mode && lhs.calibration_level == rhs.calibration_level &&
           lhs.allowed_claim_scope == rhs.allowed_claim_scope && lhs.source_id == rhs.source_id &&
           lhs.generation_path == rhs.generation_path &&
           lhs.capture_or_generation_time == rhs.capture_or_generation_time &&
           lhs.upstream_tooling == rhs.upstream_tooling && lhs.trace_kind == rhs.trace_kind &&
           lhs.notes == rhs.notes;
}

std::string profile_identity(const IndependentValidationManifest &manifest) {
    return sha256_content(manifest.device_profile_id + "\n" + manifest.device_profile_sha256 +
                          "\n" + manifest.network_profile_id + "\n" +
                          manifest.network_profile_sha256);
}

bool valid_claim_scope(const std::string &value) {
    return value == kClaimSyntheticConsistency || value == kClaimCompatibilityCrossCheck ||
           value == kClaimAwaitingCalibration || value == kClaimExploratory ||
           value == kClaimComparative || value == kClaimCalibratedPrediction ||
           value == kClaimHeldOutValidation;
}

int claim_scope_rank(const std::string &value) {
    if (value == kClaimHeldOutValidation)
        return 4;
    if (value == kClaimCalibratedPrediction)
        return 3;
    if (value == kClaimComparative)
        return 2;
    if (value == kClaimExploratory)
        return 1;
    if (valid_claim_scope(value))
        return 0;
    return -1;
}

bool region_matches(const std::map<std::string, std::string> &required,
                    const std::map<std::string, std::string> &actual) {
    return std::all_of(required.begin(), required.end(), [&actual](const auto &entry) {
        const auto value = actual.find(entry.first);
        return value != actual.end() && value->second == entry.second;
    });
}

bool metric_uses_byte_unit(const std::string &metric_kind) {
    std::string normalized;
    normalized.reserve(metric_kind.size());
    for (const char character : metric_kind)
        normalized.push_back(
            static_cast<char>(std::tolower(static_cast<unsigned char>(character))));
    return normalized == "bytes" || normalized == "byte" ||
           normalized.find("_bytes") != std::string::npos ||
           normalized.find("bytes_") != std::string::npos ||
           normalized.find("byte_count") != std::string::npos;
}

bool metric_uses_count_unit(const std::string &metric_kind) {
    std::string normalized;
    normalized.reserve(metric_kind.size());
    for (const char character : metric_kind)
        normalized.push_back(
            static_cast<char>(std::tolower(static_cast<unsigned char>(character))));
    return normalized == "count" || (normalized.size() > 6U &&
                                     normalized.compare(normalized.size() - 6U, 6U, "_count") == 0);
}

bool metric_uses_ratio_unit(const std::string &metric_kind) {
    std::string normalized;
    normalized.reserve(metric_kind.size());
    for (const char character : metric_kind)
        normalized.push_back(
            static_cast<char>(std::tolower(static_cast<unsigned char>(character))));
    return normalized == "ratio" || normalized == "coverage" || normalized == "utilization" ||
           (normalized.size() > 6U &&
            normalized.compare(normalized.size() - 6U, 6U, "_ratio") == 0) ||
           (normalized.size() > 12U &&
            normalized.compare(normalized.size() - 12U, 12U, "_utilization") == 0);
}

const std::string *expected_fit_scope(const std::string &layer) {
    static const std::string device = "device";
    static const std::string communication = "communication";
    static const std::string link = "link";
    static const std::string memory = "memory";
    static const std::string runtime = "runtime";
    static const std::string system = "system";
    if (layer == "device")
        return &device;
    if (layer == "collective")
        return &communication;
    if (layer == "network")
        return &link;
    if (layer == "kv_cache")
        return &memory;
    if (layer == "runtime")
        return &runtime;
    return &system;
}

bool subsystem_matches_layer(const std::string &layer, const std::string &subsystem) {
    static const std::map<std::string, std::set<std::string>> expected = {
        {"device", {"S4", "device"}},
        {"collective", {"S5", "collective", "communication"}},
        {"network", {"S6", "link", "network"}},
        {"kv_cache", {"S3", "kv_cache", "memory"}},
        {"runtime", {"S1", "runtime"}},
        {"request/system", {"system", "request", "S7", "S8", "S9"}},
        {"overlap", {"system", "request", "S8", "S9"}},
        {"synchronization", {"system", "request", "S8", "S9"}},
        {"feedback", {"system", "request", "S8", "S9"}},
    };
    const auto layer_it = expected.find(layer);
    return layer_it != expected.end() && layer_it->second.count(subsystem) != 0;
}

bool sample_unit_is_canonical(const IndependentValidationManifest &manifest,
                              const std::string &metric_kind, const std::string &unit) {
    if (metric_uses_byte_unit(metric_kind))
        return unit == manifest.byte_unit;
    if (metric_uses_count_unit(metric_kind))
        return unit == "count";
    if (metric_uses_ratio_unit(metric_kind))
        return unit == "ratio";
    return unit == manifest.time_unit;
}

bool sample_percentile_matches_manifest(const IndependentValidationManifest &manifest,
                                        const IndependentValidationSampleKey &key) {
    const auto required = manifest.required_percentiles.find(key.metric_kind);
    return required == manifest.required_percentiles.end() ? key.percentile == 0U
                                                           : key.percentile == required->second;
}

bool asset_scope_matches_sample(const IndependentValidationManifest &manifest,
                                const CalibrationAssetRecord &asset,
                                const IndependentValidationSampleKey &key) {
    const auto layer = manifest.budget_layers.find(key.metric_kind);
    if (layer == manifest.budget_layers.end() || asset.subsystem.empty() || asset.fit_scope.empty())
        return false;
    return asset.fit_scope == *expected_fit_scope(layer->second) &&
           subsystem_matches_layer(layer->second, asset.subsystem);
}

std::string normalized_metric_field(std::string value) {
    const auto separator = value.rfind('.');
    if (separator != std::string::npos)
        value = value.substr(separator + 1U);
    std::transform(value.begin(), value.end(), value.begin(), [](const unsigned char character) {
        return static_cast<char>(std::tolower(character));
    });
    for (const auto &suffix : {std::string("_ps"), std::string("_ns"), std::string("_us"),
                               std::string("_ms"), std::string("_s")}) {
        if (value.size() > suffix.size() &&
            value.compare(value.size() - suffix.size(), suffix.size(), suffix) == 0) {
            value.erase(value.size() - suffix.size());
            break;
        }
    }
    return value;
}

bool asset_observed_metric_matches(const CalibrationAssetRecord &asset,
                                   const std::string &metric_kind) {
    const auto expected = normalized_metric_field(metric_kind);
    return std::any_of(
        asset.observed_fields.begin(), asset.observed_fields.end(),
        [&](const auto &field) { return normalized_metric_field(field) == expected; });
}

bool profile_matches_layer(const IndependentValidationManifest &manifest,
                           const std::string &metric_kind, const std::string &profile_id) {
    const auto layer = manifest.budget_layers.find(metric_kind);
    if (layer == manifest.budget_layers.end())
        return false;
    if (layer->second == "device" || layer->second == "kv_cache")
        return profile_id == manifest.device_profile_id;
    if (layer->second == "network" || layer->second == "collective")
        return profile_id == manifest.network_profile_id;
    return profile_id == manifest.device_profile_id || profile_id == manifest.network_profile_id;
}

struct AuthenticatedObservation {
    double input = 0.0;
    double observed = 0.0;
    std::uint64_t percentile = 0;
    bool has_percentile = false;
    // New authenticated observation schemas carry the object and metric that
    // produced the sample.  Empty values denote the legacy unbound schema;
    // those samples are accepted only when the evidence chain is provably
    // unambiguous (see authenticated_observation_link_matches).
    std::string source_object_id;
    std::string metric_kind;
};

inline constexpr const char *kPercentileObservationSchemaVersion =
    "tilesim.calibration.observations.percentile.v1";
inline constexpr const char *kBoundObservationSchemaVersion =
    "tilesim.calibration.observations.bound.v1";
inline constexpr const char *kBoundPercentileObservationSchemaVersion =
    "tilesim.calibration.observations.bound.percentile.v1";

using AuthenticatedObservationIndex = std::map<std::string, AuthenticatedObservation>;

bool load_authenticated_observations(const CalibrationAssetRecord &asset,
                                     AuthenticatedObservationIndex &index) {
    try {
        const Core::JsonValue root =
            Core::JsonParser(Core::read_text_file_or_throw(asset.content_path)).parse();
        if (!root.is_object())
            return false;
        const auto &object = root.as_object();
        const auto schema = object.find("schema_version");
        const auto asset_it = object.find("asset_id");
        const auto observations_it = object.find("observations");
        if (schema == object.end() || !schema->second.is_string() ||
            (schema->second.as_string() != kCalibrationObservationSchemaVersion &&
             schema->second.as_string() != kPercentileObservationSchemaVersion &&
             schema->second.as_string() != kBoundObservationSchemaVersion &&
             schema->second.as_string() != kBoundPercentileObservationSchemaVersion) ||
            asset_it == object.end() || !asset_it->second.is_string() ||
            asset_it->second.as_string() != asset.asset_id || observations_it == object.end() ||
            !observations_it->second.is_array())
            return false;
        const std::string schema_name = schema->second.as_string();
        const bool percentile_schema = schema_name == kPercentileObservationSchemaVersion ||
                                       schema_name == kBoundPercentileObservationSchemaVersion;
        const bool bound_schema = schema_name == kBoundObservationSchemaVersion ||
                                  schema_name == kBoundPercentileObservationSchemaVersion;
        if (object.size() != 3U)
            return false;
        for (const auto &entry : observations_it->second.as_array()) {
            if (!entry.is_object())
                return false;
            const auto &observation = entry.as_object();
            const std::size_t expected_size =
                (percentile_schema ? 4U : 3U) + (bound_schema ? 2U : 0U);
            if (observation.size() != expected_size)
                return false;
            const auto id = observation.find("observation_id");
            const auto input = observation.find("input");
            const auto value = observation.find("observed");
            const auto percentile = observation.find("percentile");
            const auto source_object = observation.find("source_object_id");
            const auto metric_kind = observation.find("metric_kind");
            if (id == observation.end() || value == observation.end() || !id->second.is_string() ||
                input == observation.end() || !input->second.is_number() ||
                !value->second.is_number())
                return false;
            if (bound_schema &&
                (source_object == observation.end() || !source_object->second.is_string() ||
                 source_object->second.as_string().empty() || metric_kind == observation.end() ||
                 !metric_kind->second.is_string() || metric_kind->second.as_string().empty()))
                return false;
            if (!bound_schema &&
                (source_object != observation.end() || metric_kind != observation.end()))
                return false;
            const double input_value = input->second.as_number();
            const double observed = value->second.as_number();
            std::uint64_t percentile_value = 0;
            bool has_percentile = false;
            if (percentile != observation.end()) {
                if (!percentile_schema)
                    return false;
                if (!percentile->second.is_number() ||
                    !std::isfinite(percentile->second.as_number()) ||
                    percentile->second.as_number() < 0.0 ||
                    std::floor(percentile->second.as_number()) != percentile->second.as_number() ||
                    (percentile->second.as_number() != 50.0 &&
                     percentile->second.as_number() != 95.0 &&
                     percentile->second.as_number() != 99.0))
                    return false;
                percentile_value = static_cast<std::uint64_t>(percentile->second.as_number());
                has_percentile = true;
            }
            if (percentile_schema && !has_percentile)
                return false;
            AuthenticatedObservation parsed{input_value, observed, percentile_value,
                                            has_percentile};
            if (bound_schema) {
                parsed.source_object_id = source_object->second.as_string();
                parsed.metric_kind = metric_kind->second.as_string();
            }
            if (!std::isfinite(input_value) || !std::isfinite(observed) ||
                !index.emplace(id->second.as_string(), std::move(parsed)).second)
                return false;
        }
        return !index.empty();
    } catch (const std::exception &) {
        return false;
    }
}

bool authenticated_observation_matches(const AuthenticatedObservationIndex &index,
                                       const IndependentValidationObservation &sample) {
    const auto observation = index.find(sample.observation_id);
    if (observation == index.end() || !std::isfinite(sample.input) ||
        sample.source_object_id != sample.key.subject_id)
        return false;
    if ((!observation->second.source_object_id.empty() &&
         observation->second.source_object_id != sample.source_object_id) ||
        (!observation->second.metric_kind.empty() &&
         normalized_metric_field(observation->second.metric_kind) !=
             normalized_metric_field(sample.key.metric_kind)))
        return false;
    const double input_tolerance = std::max(1.0e-12, std::abs(observation->second.input) * 1.0e-12);
    const double value_tolerance =
        std::max(1.0e-12, std::abs(observation->second.observed) * 1.0e-12);
    if ((sample.key.percentile == 0U && observation->second.has_percentile) ||
        (sample.key.percentile != 0U && (!observation->second.has_percentile ||
                                         observation->second.percentile != sample.key.percentile)))
        return false;
    return std::isfinite(sample.value) &&
           std::abs(observation->second.input - sample.input) <= input_tolerance &&
           std::abs(observation->second.observed - sample.value) <= value_tolerance;
}

bool authenticated_observation_link_matches(const CalibrationEvidenceBundle &evidence,
                                            const std::string &asset_id,
                                            const std::string &source_object_id,
                                            const std::string &metric_kind,
                                            const std::string &observation_id,
                                            const AuthenticatedObservationIndex &index,
                                            const AuthenticatedObservation &observation) {
    // Evidence links are already checked by CA-1 for typed object identity and
    // metric identity.  IV-1 additionally narrows that chain to this exact
    // authenticated observation.  New links may name observation_id directly;
    // legacy links are accepted only when one link and one observation make the
    // association unambiguous.
    std::vector<const EvidenceChainLink *> matches;
    for (const auto &link : evidence.evidence_links) {
        if (link.calibration_asset_id != asset_id || link.metric_id.empty() ||
            normalized_metric_field(link.metric_id) != normalized_metric_field(metric_kind))
            continue;
        bool source_match = false;
        if (link.request_id == source_object_id || link.phase_id == source_object_id ||
            link.model_execution_call_id == source_object_id ||
            link.execution_fragment_id == source_object_id ||
            link.resource_operation_id == source_object_id ||
            link.model_parameter_id == source_object_id ||
            link.validation_check_id == source_object_id || link.metric_id == source_object_id)
            source_match = true;
        if (source_match)
            matches.push_back(&link);
    }
    if (matches.empty())
        return false;
    const auto exact = std::any_of(matches.begin(), matches.end(), [&](const auto *link) {
        return !link->observation_id.empty() && link->observation_id == observation_id;
    });
    if (exact)
        return true;
    if (std::any_of(matches.begin(), matches.end(),
                    [](const auto *link) { return !link->observation_id.empty(); }))
        return false;
    // Without an explicit observation identity, a legacy content file is safe
    // only if it contains one sample and exactly one matching chain link.
    return observation.source_object_id.empty() && observation.metric_kind.empty() &&
           index.size() == 1U && matches.size() == 1U;
}

bool resolve_request_metric(const Core::RequestMetricsRecord &record,
                            const std::string &metric_kind, double &value) {
    const auto normalized = normalized_metric_field(metric_kind);
    if (normalized == "ttft" && record.has_ttft_sample) {
        value = static_cast<double>(record.ttft_ps);
        return true;
    }
    if (normalized == "tpot" && record.has_tpot_sample) {
        value = static_cast<double>(record.tpot_ps);
        return true;
    }
    if ((normalized == "end_to_end_latency" || normalized == "e2e_latency" ||
         normalized == "latency") &&
        record.has_end_to_end_latency_sample) {
        value = static_cast<double>(record.end_to_end_latency_ps);
        return true;
    }
    // Wait fields are serialized for every completed request.  A zero value
    // means that the request experienced no wait; it is still a valid,
    // independently verifiable output and must not be treated as missing.
    if (normalized == "network_wait") {
        value = static_cast<double>(record.network_wait_ps);
        return true;
    }
    if (normalized == "network_backpressure") {
        value = static_cast<double>(record.network_backpressure_ps);
        return true;
    }
    if (normalized == "kv_wait") {
        value = static_cast<double>(record.kv_wait_ps);
        return true;
    }
    if (normalized == "device_wait") {
        value = static_cast<double>(record.device_wait_ps);
        return true;
    }
    if (normalized == "collective_wait") {
        value = static_cast<double>(record.collective_wait_ps);
        return true;
    }
    return false;
}

bool request_record_profile_matches(const IndependentValidationManifest &manifest,
                                    const std::string &metric_kind, const std::string &profile_id,
                                    const Core::RequestMetricsRecord &record) {
    const auto layer = manifest.budget_layers.find(metric_kind);
    if (layer == manifest.budget_layers.end())
        return false;
    if (layer->second == "device" || layer->second == "kv_cache")
        return !record.device_profile.empty() && record.device_profile == profile_id;
    if (layer->second == "network" || layer->second == "collective")
        return !record.network_profile.empty() && record.network_profile == profile_id;
    return (!record.device_profile.empty() && record.device_profile == profile_id) ||
           (!record.network_profile.empty() && record.network_profile == profile_id);
}

bool request_record_profile_asset_matches(
    const IndependentValidationManifest &manifest, const std::string &metric_kind,
    const std::string &profile_id, const Core::RequestMetricsRecord &record,
    const std::map<std::string, const CalibrationAssetRecord *> &assets_by_id) {
    if (!request_record_profile_matches(manifest, metric_kind, profile_id, record))
        return false;
    const auto layer = manifest.budget_layers.find(metric_kind);
    if (layer == manifest.budget_layers.end())
        return false;
    const bool use_device = layer->second == "device" || layer->second == "kv_cache";
    const bool use_network = layer->second == "network" || layer->second == "collective";
    const auto matches = [&](const std::string &record_profile, const std::string &asset_id,
                             const std::string &expected_profile, const std::string &expected_sha) {
        if (record_profile != expected_profile || asset_id.empty())
            return false;
        const auto asset = assets_by_id.find(asset_id);
        return asset != assets_by_id.end() && asset->second->sha256 == expected_sha;
    };
    if (use_device)
        return matches(record.device_profile, record.device_profile_asset_id,
                       manifest.device_profile_id, manifest.device_profile_sha256);
    if (use_network)
        return matches(record.network_profile, record.network_profile_asset_id,
                       manifest.network_profile_id, manifest.network_profile_sha256);
    return matches(record.device_profile, record.device_profile_asset_id,
                   manifest.device_profile_id, manifest.device_profile_sha256) ||
           matches(record.network_profile, record.network_profile_asset_id,
                   manifest.network_profile_id, manifest.network_profile_sha256);
}

bool report_profile_lineage_matches(
    const IndependentValidationManifest &manifest, const std::string &metric_kind,
    const std::string &profile_id, const Core::MetricsReport &report,
    const std::map<std::string, const CalibrationAssetRecord *> &assets_by_id) {
    return std::any_of(report.request_metrics.begin(), report.request_metrics.end(),
                       [&](const auto &record) {
                           return record.status == "completed" &&
                                  request_record_profile_asset_matches(
                                      manifest, metric_kind, profile_id, record, assets_by_id);
                       });
}

bool record_profile_asset_matches(const IndependentValidationManifest &manifest,
                                  const std::string &metric_kind, const std::string &profile_id,
                                  const std::string &asset_id,
                                  const Core::RequestMetricsRecord &record) {
    const auto layer = manifest.budget_layers.find(metric_kind);
    if (layer == manifest.budget_layers.end())
        return false;
    if (layer->second == "device" || layer->second == "kv_cache")
        return record.device_profile == profile_id && record.device_profile_asset_id == asset_id;
    if (layer->second == "network" || layer->second == "collective")
        return record.network_profile == profile_id && record.network_profile_asset_id == asset_id;
    return (record.device_profile == profile_id && record.device_profile_asset_id == asset_id) ||
           (record.network_profile == profile_id && record.network_profile_asset_id == asset_id);
}

bool report_profile_asset_lineage_matches(const IndependentValidationManifest &manifest,
                                          const std::string &metric_kind,
                                          const std::string &profile_id,
                                          const std::string &asset_id,
                                          const std::string &subject_id,
                                          const Core::MetricsReport &report) {
    const auto selected =
        std::find_if(report.request_metrics.begin(), report.request_metrics.end(),
                     [&](const auto &record) { return record.request_id == subject_id; });
    if (selected != report.request_metrics.end())
        return selected->status == "completed" &&
               record_profile_asset_matches(manifest, metric_kind, profile_id, asset_id, *selected);
    return std::any_of(report.request_metrics.begin(), report.request_metrics.end(),
                       [&](const auto &record) {
                           return record.status == "completed" &&
                                  record_profile_asset_matches(manifest, metric_kind, profile_id,
                                                               asset_id, record);
                       });
}

bool is_request_level_metric(const std::string &metric_kind) {
    const auto normalized = normalized_metric_field(metric_kind);
    return normalized == "ttft" || normalized == "tpot" || normalized == "end_to_end_latency" ||
           normalized == "e2e_latency" || normalized == "latency" || normalized == "network_wait" ||
           normalized == "network_backpressure" || normalized == "kv_wait" ||
           normalized == "device_wait" || normalized == "collective_wait";
}

bool convert_report_value_to_unit(const Core::LayerErrorBudgetEntry &entry,
                                  const IndependentValidationManifest &manifest,
                                  const std::string &metric_kind, const std::string &unit,
                                  double &value) {
    if (!sample_unit_is_canonical(manifest, metric_kind, unit) ||
        !std::isfinite(entry.observed_value))
        return false;
    if (entry.unit == unit) {
        value = entry.observed_value;
        return true;
    }
    if (metric_uses_byte_unit(metric_kind) || metric_uses_count_unit(metric_kind) ||
        metric_uses_ratio_unit(metric_kind) || manifest.time_unit != "ps" || unit != "ps")
        return false;
    static const std::map<std::string, double> to_ps = {
        {"ns", 1.0e3}, {"us", 1.0e6}, {"ms", 1.0e9}, {"s", 1.0e12}};
    const auto factor = to_ps.find(entry.unit);
    if (factor == to_ps.end())
        return false;
    value = entry.observed_value * factor->second;
    return std::isfinite(value);
}

bool simulation_value_matches_run_output(
    const IndependentValidationRequest &request, const IndependentValidationSimulation &sample,
    const std::map<std::string, const CalibrationAssetRecord *> &assets_by_id) {
    if ((request.metrics_report == nullptr && request.validation_report == nullptr) ||
        sample.source_object_id.empty())
        return false;
    if (request.metrics_report != nullptr)
        for (const auto &selection : request.metrics_report->percentile_subjects) {
            if (selection.metric_kind != sample.source_object_id ||
                selection.metric_kind != sample.key.metric_kind ||
                selection.percentile != sample.key.percentile ||
                sample.key.unit != request.manifest.time_unit)
                continue;
            const bool selected_request =
                selection.selected_request_id == sample.key.subject_id ||
                (selection.selected_request_id.empty() &&
                 std::find(selection.member_request_ids.begin(), selection.member_request_ids.end(),
                           sample.key.subject_id) != selection.member_request_ids.end());
            if (!selected_request)
                continue;
            const auto record = std::find_if(
                request.metrics_report->request_metrics.begin(),
                request.metrics_report->request_metrics.end(),
                [&sample](const auto &entry) { return entry.request_id == sample.key.subject_id; });
            if (record == request.metrics_report->request_metrics.end() ||
                record->status != "completed" ||
                !request_record_profile_asset_matches(request.manifest, sample.key.metric_kind,
                                                      sample.key.profile_id, *record, assets_by_id))
                continue;
            const double resolved = static_cast<double>(selection.value_ps);
            const double tolerance = std::max(1.0e-12, std::abs(resolved) * 1.0e-12);
            return std::isfinite(sample.value) && std::abs(resolved - sample.value) <= tolerance;
        }
    if (sample.key.percentile != 0U)
        return false;
    if (request.validation_report != nullptr) {
        for (const auto &entry : request.validation_report->error_budget) {
            if (entry.metric_id != sample.source_object_id ||
                entry.metric_id != sample.key.metric_kind)
                continue;
            const auto layer = request.manifest.budget_layers.find(sample.key.metric_kind);
            if (layer == request.manifest.budget_layers.end() ||
                !subsystem_matches_layer(layer->second, entry.subsystem))
                continue;
            double resolved = 0.0;
            if (!convert_report_value_to_unit(entry, request.manifest, sample.key.metric_kind,
                                              sample.key.unit, resolved))
                continue;
            if (request.metrics_report == nullptr)
                continue;
            if (is_request_level_metric(sample.key.metric_kind)) {
                const auto record =
                    std::find_if(request.metrics_report->request_metrics.begin(),
                                 request.metrics_report->request_metrics.end(),
                                 [&sample](const auto &candidate) {
                                     return candidate.request_id == sample.key.subject_id;
                                 });
                if (record == request.metrics_report->request_metrics.end() ||
                    record->status != "completed" ||
                    !request_record_profile_asset_matches(request.manifest, sample.key.metric_kind,
                                                          sample.key.profile_id, *record,
                                                          assets_by_id))
                    continue;
            } else if (!report_profile_lineage_matches(request.manifest, sample.key.metric_kind,
                                                       sample.key.profile_id,
                                                       *request.metrics_report, assets_by_id)) {
                continue;
            }
            const double tolerance = std::max(1.0e-12, std::abs(resolved) * 1.0e-12);
            return std::isfinite(sample.value) && std::abs(resolved - sample.value) <= tolerance;
        }
    }
    if (sample.key.subject_id != sample.source_object_id)
        return false;
    if (request.metrics_report == nullptr)
        return false;
    const auto &records = request.metrics_report->request_metrics;
    const auto record = std::find_if(records.begin(), records.end(), [&sample](const auto &entry) {
        return entry.request_id == sample.source_object_id;
    });
    if (record == records.end() || record->status != "completed" ||
        sample.key.unit != request.manifest.time_unit)
        return false;
    if (!request_record_profile_matches(request.manifest, sample.key.metric_kind,
                                        sample.key.profile_id, *record))
        return false;
    double resolved = 0.0;
    if (!resolve_request_metric(*record, sample.key.metric_kind, resolved))
        return false;
    const double tolerance = std::max(1.0e-12, std::abs(resolved) * 1.0e-12);
    return std::isfinite(resolved) && std::isfinite(sample.value) &&
           std::abs(resolved - sample.value) <= tolerance;
}

bool evidence_object_known(const EvidenceObjectCatalog &objects, const std::string &object_id) {
    return objects.metric_ids.count(object_id) != 0 || objects.request_ids.count(object_id) != 0 ||
           objects.phase_ids.count(object_id) != 0 ||
           objects.model_execution_call_ids.count(object_id) != 0 ||
           objects.execution_fragment_ids.count(object_id) != 0 ||
           objects.resource_operation_ids.count(object_id) != 0 ||
           objects.model_parameter_ids.count(object_id) != 0 ||
           objects.validation_check_ids.count(object_id) != 0;
}

bool evidence_object_bound_to_asset(const CalibrationEvidenceBundle &evidence,
                                    const std::string &object_id, const std::string &asset_id,
                                    const std::string &metric_kind) {
    const auto &objects = evidence.objects;
    std::size_t namespace_matches = 0;
    enum class ObjectNamespace {
        Metric,
        Request,
        Phase,
        ModelExecutionCall,
        ExecutionFragment,
        ResourceOperation,
        ModelParameter,
        ValidationCheck
    } object_namespace = ObjectNamespace::Metric;
    const auto select_namespace = [&](bool present, ObjectNamespace value) {
        if (present) {
            ++namespace_matches;
            object_namespace = value;
        }
    };
    select_namespace(objects.metric_ids.count(object_id) != 0, ObjectNamespace::Metric);
    select_namespace(objects.request_ids.count(object_id) != 0, ObjectNamespace::Request);
    select_namespace(objects.phase_ids.count(object_id) != 0, ObjectNamespace::Phase);
    select_namespace(objects.model_execution_call_ids.count(object_id) != 0,
                     ObjectNamespace::ModelExecutionCall);
    select_namespace(objects.execution_fragment_ids.count(object_id) != 0,
                     ObjectNamespace::ExecutionFragment);
    select_namespace(objects.resource_operation_ids.count(object_id) != 0,
                     ObjectNamespace::ResourceOperation);
    select_namespace(objects.model_parameter_ids.count(object_id) != 0,
                     ObjectNamespace::ModelParameter);
    select_namespace(objects.validation_check_ids.count(object_id) != 0,
                     ObjectNamespace::ValidationCheck);
    if (namespace_matches != 1U)
        return false;
    if (object_namespace == ObjectNamespace::Metric &&
        normalized_metric_field(object_id) != normalized_metric_field(metric_kind))
        return false;
    return std::any_of(evidence.evidence_links.begin(), evidence.evidence_links.end(),
                       [&object_id, &asset_id, &metric_kind, object_namespace](const auto &link) {
                           if (link.calibration_asset_id != asset_id)
                               return false;
                           if (normalized_metric_field(link.metric_id) !=
                               normalized_metric_field(metric_kind))
                               return false;
                           switch (object_namespace) {
                           case ObjectNamespace::Metric:
                               return link.metric_id == object_id;
                           case ObjectNamespace::Request:
                               return link.request_id == object_id;
                           case ObjectNamespace::Phase:
                               return link.phase_id == object_id;
                           case ObjectNamespace::ModelExecutionCall:
                               return link.model_execution_call_id == object_id;
                           case ObjectNamespace::ExecutionFragment:
                               return link.execution_fragment_id == object_id;
                           case ObjectNamespace::ResourceOperation:
                               return link.resource_operation_id == object_id;
                           case ObjectNamespace::ModelParameter:
                               return link.model_parameter_id == object_id;
                           case ObjectNamespace::ValidationCheck:
                               return link.validation_check_id == object_id;
                           }
                           return false;
                       });
}

bool real_authenticated(const CalibrationAssetRecord &asset) {
    return asset.source_mode == Core::TraceSourceMode::RealTrace &&
           asset.authenticated_collection && !asset.collector_attestation.empty() &&
           asset.purpose == CalibrationAssetPurpose::Calibration;
}

bool real_held_out_authenticated(const CalibrationAssetRecord &asset) {
    return asset.source_mode == Core::TraceSourceMode::RealTrace &&
           asset.authenticated_collection && !asset.collector_attestation.empty() &&
           asset.purpose == CalibrationAssetPurpose::HeldOutValidation;
}

std::string metric_sort_key(const IndependentValidationMetricResult &metric) {
    return metric.metric_kind + "\n" + metric.hardware_scope + "\n" + metric.unit + "\n" +
           metric.lane + "\n" + metric.profile_id + "\n" + map_canonical(metric.operating_region) +
           "\n" + std::to_string(metric.percentile);
}

double p95(std::vector<double> values) {
    if (values.empty())
        return 0.0;
    std::sort(values.begin(), values.end());
    const auto index =
        static_cast<std::size_t>(std::ceil(static_cast<double>(values.size()) * 0.95)) - 1U;
    return values[std::min(index, values.size() - 1U)];
}

} // namespace

std::string independent_validation_sample_identity(const IndependentValidationSampleKey &key) {
    return sha256_content(sample_key_canonical(key));
}

std::string
independent_validation_manifest_identity(const IndependentValidationManifest &manifest) {
    auto sorted = [](std::vector<std::string> values) {
        std::sort(values.begin(), values.end());
        return values;
    };
    const auto metric_definitions = sorted(manifest.metric_definitions);
    std::ostringstream out;
    auto append = [&out](const std::string &value) { out << value.size() << ':' << value; };
    append(manifest.schema_version);
    append(manifest.validation_id);
    append(run_manifest_identity(manifest.run_manifest));
    append(manifest.hardware_scope);
    append(manifest.topology_summary);
    append(manifest.trace_summary);
    append(manifest.parameter_summary);
    append(manifest.configuration_summary);
    append(manifest.device_profile_id);
    append(manifest.device_profile_sha256);
    append(manifest.network_profile_id);
    append(manifest.network_profile_sha256);
    append(
        asset_pairs_canonical(manifest.calibration_asset_ids, manifest.calibration_asset_sha256));
    append(asset_pairs_canonical(manifest.held_out_asset_ids, manifest.held_out_asset_sha256));
    append(map_canonical(manifest.timing_boundaries));
    append(manifest.time_unit);
    append(manifest.byte_unit);
    append(manifest.scenario_id);
    append(manifest.sample_match_rule);
    for (const auto &metric : metric_definitions) {
        const auto budget = manifest.error_budgets.find(metric);
        const auto layer = manifest.budget_layers.find(metric);
        const auto count = manifest.minimum_sample_counts.find(metric);
        append(metric);
        append(budget == manifest.error_budgets.end() ? std::string("0") : number(budget->second));
        append(layer == manifest.budget_layers.end() ? std::string() : layer->second);
        out << (count == manifest.minimum_sample_counts.end() ? 0U : count->second) << ';';
    }
    append(uint_map_canonical(manifest.required_percentiles));
    out << manifest.deterministic_seed << ';';
    append(manifest.deterministic_parameters);
    append(manifest.generation_command);
    append(manifest.tool_version);
    append(manifest.requested_claim_scope);
    append(manifest.frozen ? "true" : "false");
    return sha256_content(out.str());
}

Core::ContractResult
validate_independent_validation_manifest(const IndependentValidationManifest &manifest) {
    Core::ContractResult result = Core::contract_success();
    if (manifest.schema_version != kIndependentValidationManifestSchemaVersion)
        add_manifest_error(result, "IV1_MANIFEST_SCHEMA_UNSUPPORTED",
                           "unsupported independent validation manifest schema", "/schema_version");
    if (!nonempty(manifest.validation_id))
        add_manifest_error(result, "IV1_MANIFEST_VALIDATION_ID_REQUIRED",
                           "validation_id is required", "/validation_id");
    const Core::ContractResult run_result = validate_run_manifest(manifest.run_manifest);
    result.errors.insert(result.errors.end(), run_result.errors.begin(), run_result.errors.end());
    if (!nonempty(manifest.hardware_scope))
        add_manifest_error(result, "IV1_MANIFEST_HARDWARE_REQUIRED", "hardware_scope is required",
                           "/hardware_scope");
    else if (manifest.hardware_scope != manifest.run_manifest.gpu_model)
        add_manifest_error(result, "IV1_MANIFEST_HARDWARE_MISMATCH",
                           "hardware_scope must match the frozen run gpu_model", "/hardware_scope");
    if (!nonempty(manifest.topology_summary))
        add_manifest_error(result, "IV1_MANIFEST_TOPOLOGY_REQUIRED", "topology_summary is required",
                           "/topology_summary");
    if (!nonempty(manifest.device_profile_id) || !nonempty(manifest.device_profile_sha256))
        add_manifest_error(result, "IV1_MANIFEST_DEVICE_PROFILE_REQUIRED",
                           "device profile identity and digest are required", "/device_profile");
    else if (!valid_sha256(manifest.device_profile_sha256))
        add_manifest_error(result, "IV1_MANIFEST_PROFILE_SHA_INVALID",
                           "device profile digest must be a lowercase SHA-256",
                           "/device_profile_sha256");
    if (!nonempty(manifest.network_profile_id) || !nonempty(manifest.network_profile_sha256))
        add_manifest_error(result, "IV1_MANIFEST_NETWORK_PROFILE_REQUIRED",
                           "network profile identity and digest are required", "/network_profile");
    else if (!valid_sha256(manifest.network_profile_sha256))
        add_manifest_error(result, "IV1_MANIFEST_PROFILE_SHA_INVALID",
                           "network profile digest must be a lowercase SHA-256",
                           "/network_profile_sha256");
    if (manifest.time_unit != "ps" || manifest.byte_unit != "bytes")
        add_manifest_error(result, "IV1_MANIFEST_UNIT_UNSUPPORTED",
                           "IV-1 requires canonical ps and bytes units", "/units");
    if (!nonempty(manifest.scenario_id) || !nonempty(manifest.sample_match_rule))
        add_manifest_error(result, "IV1_MANIFEST_MATCH_RULE_REQUIRED",
                           "scenario_id and sample_match_rule are required", "/sample_match_rule");
    else if (manifest.sample_match_rule != kIndependentValidationSampleMatchRule)
        add_manifest_error(result, "IV1_MANIFEST_MATCH_RULE_UNSUPPORTED",
                           "IV-1 only supports the declared scenario/request or observation rule",
                           "/sample_match_rule");
    if (!manifest.frozen)
        add_manifest_error(result, "IV1_MANIFEST_NOT_FROZEN",
                           "validation configuration must be frozen before execution", "/frozen");
    if (manifest.metric_definitions.empty())
        add_manifest_error(result, "IV1_MANIFEST_METRICS_REQUIRED",
                           "at least one metric is required", "/metric_definitions");
    std::set<std::string> metrics;
    for (const auto &metric : manifest.metric_definitions) {
        if (!metrics.insert(metric).second)
            add_manifest_error(result, "IV1_MANIFEST_DUPLICATE_METRIC", "metric is repeated",
                               metric);
        const auto budget = manifest.error_budgets.find(metric);
        if (budget == manifest.error_budgets.end() || !valid_budget(budget->second))
            add_manifest_error(result, "IV1_MANIFEST_INVALID_BUDGET",
                               "metric requires a finite budget in [0,1]",
                               "/error_budgets/" + metric);
        const auto layer = manifest.budget_layers.find(metric);
        if (layer == manifest.budget_layers.end() || layer->second.empty())
            add_manifest_error(result, "IV1_MANIFEST_LAYER_REQUIRED", "metric layer is required",
                               "/budget_layers/" + metric);
        else if (!valid_layer(layer->second))
            add_manifest_error(result, "IV1_MANIFEST_LAYER_INVALID",
                               "metric layer is not a recognized IV-1 layer",
                               "/budget_layers/" + metric);
        const auto count = manifest.minimum_sample_counts.find(metric);
        if (count == manifest.minimum_sample_counts.end() || count->second == 0)
            add_manifest_error(result, "IV1_MANIFEST_SAMPLE_COUNT_REQUIRED",
                               "metric requires a positive minimum sample count",
                               "/minimum_sample_counts/" + metric);
        const auto percentile = manifest.required_percentiles.find(metric);
        if (percentile != manifest.required_percentiles.end() &&
            (percentile->second != 50U && percentile->second != 95U && percentile->second != 99U))
            add_manifest_error(result, "IV1_MANIFEST_PERCENTILE_INVALID",
                               "required percentile must be 50, 95, or 99",
                               "/required_percentiles/" + metric);
    }
    for (const auto &entry : manifest.error_budgets)
        if (metrics.find(entry.first) == metrics.end())
            add_manifest_error(result, "IV1_MANIFEST_UNDECLARED_BUDGET",
                               "error budget is not declared in metric_definitions",
                               "/error_budgets/" + entry.first);
    for (const auto &entry : manifest.budget_layers)
        if (metrics.find(entry.first) == metrics.end())
            add_manifest_error(result, "IV1_MANIFEST_UNDECLARED_LAYER",
                               "budget layer is not declared in metric_definitions",
                               "/budget_layers/" + entry.first);
    for (const auto &entry : manifest.minimum_sample_counts)
        if (metrics.find(entry.first) == metrics.end())
            add_manifest_error(result, "IV1_MANIFEST_UNDECLARED_SAMPLE_COUNT",
                               "sample count is not declared in metric_definitions",
                               "/minimum_sample_counts/" + entry.first);
    for (const auto &entry : manifest.required_percentiles)
        if (metrics.find(entry.first) == metrics.end())
            add_manifest_error(result, "IV1_MANIFEST_UNDECLARED_PERCENTILE",
                               "required percentile is not declared in metric_definitions",
                               "/required_percentiles/" + entry.first);
    if (manifest.timing_boundaries.empty())
        add_manifest_error(result, "IV1_MANIFEST_TIMING_BOUNDARIES_REQUIRED",
                           "timing boundaries are required for an independent comparison",
                           "/timing_boundaries");
    else if (manifest.timing_boundaries != manifest.run_manifest.timing_boundaries)
        add_manifest_error(result, "IV1_MANIFEST_TIMING_BOUNDARIES_MISMATCH",
                           "wrapper timing boundaries must match the frozen run manifest",
                           "/timing_boundaries");
    if (manifest.requested_claim_scope.empty())
        add_manifest_error(result, "IV1_MANIFEST_CLAIM_SCOPE_REQUIRED",
                           "requested_claim_scope must be frozen explicitly",
                           "/requested_claim_scope");
    else if (!valid_claim_scope(manifest.requested_claim_scope))
        add_manifest_error(result, "IV1_MANIFEST_CLAIM_SCOPE_INVALID",
                           "requested claim scope is not recognized", "/requested_claim_scope");
    if (manifest.calibration_asset_ids.size() != manifest.calibration_asset_sha256.size())
        add_manifest_error(result, "IV1_MANIFEST_CALIBRATION_ASSET_BINDING",
                           "calibration asset ids and digests must have equal length",
                           "/calibration_asset_ids");
    for (const auto &hash : manifest.calibration_asset_sha256)
        if (!valid_sha256(hash))
            add_manifest_error(result, "IV1_MANIFEST_ASSET_SHA_INVALID",
                               "calibration asset digest must be a lowercase SHA-256",
                               "/calibration_asset_sha256");
    if (manifest.held_out_asset_ids.size() != manifest.held_out_asset_sha256.size())
        add_manifest_error(result, "IV1_MANIFEST_HELD_OUT_ASSET_BINDING",
                           "held-out asset ids and digests must have equal length",
                           "/held_out_asset_ids");
    for (const auto &hash : manifest.held_out_asset_sha256)
        if (!valid_sha256(hash))
            add_manifest_error(result, "IV1_MANIFEST_ASSET_SHA_INVALID",
                               "held-out asset digest must be a lowercase SHA-256",
                               "/held_out_asset_sha256");
    std::set<std::string> ids(manifest.calibration_asset_ids.begin(),
                              manifest.calibration_asset_ids.end());
    if (ids.size() != manifest.calibration_asset_ids.size())
        add_manifest_error(result, "IV1_ASSET_ID_DUPLICATE", "calibration asset id is repeated",
                           "/calibration_asset_ids");
    std::set<std::string> calibration_hash_set(manifest.calibration_asset_sha256.begin(),
                                               manifest.calibration_asset_sha256.end());
    if (calibration_hash_set.size() != manifest.calibration_asset_sha256.size())
        add_manifest_error(result, "IV1_ASSET_SHA_DUPLICATE",
                           "calibration asset digest is repeated", "/calibration_asset_sha256");
    for (const auto &id : manifest.held_out_asset_ids) {
        if (ids.find(id) != ids.end())
            add_manifest_error(result, "IV1_ASSET_ID_CROSS_LANE", "asset id appears in both lanes",
                               id);
    }
    std::set<std::string> hashes(manifest.calibration_asset_sha256.begin(),
                                 manifest.calibration_asset_sha256.end());
    const std::set<std::string> held_out_hash_set(manifest.held_out_asset_sha256.begin(),
                                                  manifest.held_out_asset_sha256.end());
    if (held_out_hash_set.size() != manifest.held_out_asset_sha256.size())
        add_manifest_error(result, "IV1_ASSET_SHA_DUPLICATE", "held-out asset digest is repeated",
                           "/held_out_asset_sha256");
    if (std::set<std::string>(manifest.held_out_asset_ids.begin(),
                              manifest.held_out_asset_ids.end())
            .size() != manifest.held_out_asset_ids.size())
        add_manifest_error(result, "IV1_ASSET_ID_DUPLICATE", "held-out asset id is repeated",
                           "/held_out_asset_ids");
    for (const auto &hash : manifest.held_out_asset_sha256) {
        if (hashes.find(hash) != hashes.end())
            add_manifest_error(result, "IV1_ASSET_SHA_CROSS_LANE",
                               "asset digest appears in both lanes", hash);
    }
    if (!result.errors.empty())
        result.status = Core::ResultStatus::Rejected;
    return result;
}

IndependentValidationResult
run_independent_validation(const IndependentValidationRequest &request) {
    IndependentValidationResult output;
    output.result = Core::contract_success();
    output.report.validation_id = request.manifest.validation_id;
    output.report.validation_manifest_identity =
        independent_validation_manifest_identity(request.manifest);
    output.report.run_id = request.manifest.run_manifest.run_id;
    output.report.run_manifest_identity = run_manifest_identity(request.manifest.run_manifest);
    output.report.profile_identity = profile_identity(request.manifest);
    output.report.provenance = request.manifest.run_manifest.provenance;
    for (const auto &pair : sorted_asset_pairs(request.manifest.calibration_asset_ids,
                                               request.manifest.calibration_asset_sha256)) {
        output.report.calibration_asset_ids.push_back(pair.first);
        output.report.calibration_asset_sha256.push_back(pair.second);
    }
    for (const auto &pair : sorted_asset_pairs(request.manifest.held_out_asset_ids,
                                               request.manifest.held_out_asset_sha256)) {
        output.report.held_out_asset_ids.push_back(pair.first);
        output.report.held_out_asset_sha256.push_back(pair.second);
    }

    const Core::ContractResult manifest_result =
        validate_independent_validation_manifest(request.manifest);
    output.result.errors.insert(output.result.errors.end(), manifest_result.errors.begin(),
                                manifest_result.errors.end());
    for (const auto &error : manifest_result.errors)
        output.report.errors.push_back(error.code + ":" + error.message);
    if (!manifest_result.succeeded()) {
        output.report.downgrade_reasons.push_back("validation manifest failed closed");
        output.report.effective_claim_scope = kClaimAwaitingCalibration;
        output.result.status = Core::ResultStatus::Rejected;
        output.report.report_id = independent_validation_report_identity(output.report);
        return output;
    }

    if (request.held_out_used_for_fitting || request.held_out_changed_model_selection) {
        add_error(output.result, output.report, "IV1_HELD_OUT_INFLUENCED_FIT",
                  "held-out evidence influenced fitting or model selection", "/held_out");
    }
    if (request.metrics_report == nullptr || request.validation_report == nullptr ||
        request.execution_envelope == nullptr) {
        add_error(output.result, output.report, "IV1_ARTIFACT_BINDING_REQUIRED",
                  "metrics, validation, and execution-envelope artifacts are required",
                  "/artifacts");
    }

    const bool run_bound_evidence = request.metrics_report != nullptr &&
                                    request.validation_report != nullptr &&
                                    request.execution_envelope != nullptr;
    const CalibrationEvidenceValidationResult evidence_result =
        run_bound_evidence
            ? validate_calibration_evidence(request.evidence, *request.metrics_report,
                                            request.tail_report, *request.execution_envelope,
                                            *request.validation_report)
            : validate_calibration_evidence(request.evidence);
    if (run_manifest_identity(request.evidence.run_manifest) !=
        run_manifest_identity(request.manifest.run_manifest))
        add_error(output.result, output.report, "IV1_EVIDENCE_RUN_MANIFEST_MISMATCH",
                  "evidence bundle run manifest does not match the frozen validation manifest",
                  "/evidence/run_manifest");
    const ClaimScopeDecision ca_claim =
        resolve_claim_scope(request.manifest.run_manifest, request.evidence.assets,
                            request.evidence.calibration_workflow_passed,
                            request.evidence.independent_held_out_validation);
    output.report.effective_claim_scope = ca_claim.effective_scope;
    output.report.downgrade_reasons.insert(output.report.downgrade_reasons.end(),
                                           ca_claim.reasons.begin(), ca_claim.reasons.end());
    output.report.calibration_workflow_identity = evidence_result.report_identity;
    if (!evidence_result.result.succeeded()) {
        for (const auto &error : evidence_result.result.errors)
            add_error(output.result, output.report, error.code, error.message, error.field_path);
    }

    std::set<std::string> calibration_ids(request.manifest.calibration_asset_ids.begin(),
                                          request.manifest.calibration_asset_ids.end());
    std::set<std::string> held_out_ids(request.manifest.held_out_asset_ids.begin(),
                                       request.manifest.held_out_asset_ids.end());
    std::set<std::string> calibration_hashes(request.manifest.calibration_asset_sha256.begin(),
                                             request.manifest.calibration_asset_sha256.end());
    std::set<std::string> held_out_hashes(request.manifest.held_out_asset_sha256.begin(),
                                          request.manifest.held_out_asset_sha256.end());
    std::map<std::string, std::string> calibration_asset_bindings;
    std::map<std::string, std::string> held_out_asset_bindings;
    for (const auto &pair : sorted_asset_pairs(request.manifest.calibration_asset_ids,
                                               request.manifest.calibration_asset_sha256))
        calibration_asset_bindings.emplace(pair.first, pair.second);
    for (const auto &pair : sorted_asset_pairs(request.manifest.held_out_asset_ids,
                                               request.manifest.held_out_asset_sha256))
        held_out_asset_bindings.emplace(pair.first, pair.second);
    std::map<std::string, const CalibrationAssetRecord *> assets_by_id;
    std::set<std::string> all_asset_ids;
    std::set<std::string> all_asset_hashes;
    bool has_real_calibration = false;
    bool has_real_held_out = false;
    std::map<std::string, AuthenticatedObservationIndex> authenticated_observations;
    for (const auto &asset : request.evidence.assets) {
        assets_by_id.emplace(asset.asset_id, &asset);
        if (!all_asset_ids.insert(asset.asset_id).second)
            add_error(output.result, output.report, "IV1_ASSET_ID_DUPLICATE",
                      "asset id is duplicated", "/assets/asset_id");
        if (!all_asset_hashes.insert(asset.sha256).second)
            add_error(output.result, output.report, "IV1_ASSET_SHA_DUPLICATE",
                      "asset digest is duplicated", "/assets/sha256");
        if (calibration_ids.count(asset.asset_id) && held_out_ids.count(asset.asset_id))
            add_error(output.result, output.report, "IV1_ASSET_ID_CROSS_LANE",
                      "asset id appears in both lanes", asset.asset_id);
        if (calibration_hashes.count(asset.sha256) && held_out_hashes.count(asset.sha256))
            add_error(output.result, output.report, "IV1_ASSET_SHA_CROSS_LANE",
                      "asset digest appears in both lanes", asset.sha256);
        const bool in_calibration = calibration_ids.count(asset.asset_id) != 0;
        const bool in_held_out = held_out_ids.count(asset.asset_id) != 0;
        if (in_calibration || in_held_out) {
            const auto &expected_bindings =
                in_calibration ? calibration_asset_bindings : held_out_asset_bindings;
            const auto expected = expected_bindings.find(asset.asset_id);
            const bool exact_binding =
                expected != expected_bindings.end() && expected->second == asset.sha256;
            if (!exact_binding)
                add_error(output.result, output.report, "IV1_ASSET_SHA_MISMATCH",
                          "asset digest does not match the frozen manifest", asset.asset_id);
            if (in_calibration && asset.purpose != CalibrationAssetPurpose::Calibration)
                add_error(output.result, output.report, "IV1_ASSET_PURPOSE_MISMATCH",
                          "calibration lane contains a non-calibration asset", asset.asset_id);
            if (in_held_out && asset.purpose != CalibrationAssetPurpose::HeldOutValidation)
                add_error(output.result, output.report, "IV1_ASSET_PURPOSE_MISMATCH",
                          "held-out lane contains a non-held-out asset", asset.asset_id);
            if (asset.hardware_environment != request.manifest.hardware_scope)
                add_error(output.result, output.report, "IV1_ASSET_HARDWARE_MISMATCH",
                          "asset hardware environment does not match the frozen hardware scope",
                          asset.asset_id);
            if (exact_binding && in_calibration && real_authenticated(asset))
                has_real_calibration = true;
            if (exact_binding && in_held_out && real_held_out_authenticated(asset))
                has_real_held_out = true;
            if (exact_binding &&
                (real_authenticated(asset) || real_held_out_authenticated(asset))) {
                AuthenticatedObservationIndex index;
                if (!load_authenticated_observations(asset, index))
                    add_error(output.result, output.report, "IV1_AUTHENTICATED_ASSET_INVALID",
                              "authenticated asset observations could not be parsed and indexed",
                              asset.asset_id);
                else
                    authenticated_observations.emplace(asset.asset_id, std::move(index));
            }
        }
    }
    if (request.metrics_report != nullptr) {
        const auto profile_digest_bound = [&](const std::string &profile_id,
                                              const std::string &profile_sha256,
                                              bool device_profile) {
            return std::any_of(
                request.metrics_report->request_metrics.begin(),
                request.metrics_report->request_metrics.end(), [&](const auto &record) {
                    const auto &record_profile =
                        device_profile ? record.device_profile : record.network_profile;
                    const auto &record_asset_id = device_profile ? record.device_profile_asset_id
                                                                 : record.network_profile_asset_id;
                    const auto asset = assets_by_id.find(record_asset_id);
                    return record.status == "completed" && record_profile == profile_id &&
                           asset != assets_by_id.end() && asset->second->sha256 == profile_sha256;
                });
        };
        if (!profile_digest_bound(request.manifest.device_profile_id,
                                  request.manifest.device_profile_sha256, true))
            add_error(output.result, output.report, "IV1_DEVICE_PROFILE_DIGEST_UNBOUND",
                      "run metrics do not bind the frozen device profile digest",
                      "/device_profile_sha256");
        if (!profile_digest_bound(request.manifest.network_profile_id,
                                  request.manifest.network_profile_sha256, false))
            add_error(output.result, output.report, "IV1_NETWORK_PROFILE_DIGEST_UNBOUND",
                      "run metrics do not bind the frozen network profile digest",
                      "/network_profile_sha256");
    }
    for (const auto &id : request.manifest.calibration_asset_ids) {
        if (all_asset_ids.find(id) == all_asset_ids.end())
            add_error(output.result, output.report, "IV1_CALIBRATION_ASSET_NOT_FOUND",
                      "manifest calibration asset is absent from evidence", id);
    }
    for (const auto &id : request.manifest.held_out_asset_ids) {
        if (all_asset_ids.find(id) == all_asset_ids.end())
            add_error(output.result, output.report, "IV1_HELD_OUT_ASSET_NOT_FOUND",
                      "manifest held-out asset is absent from evidence", id);
    }
    std::set<std::string> observation_ids;
    std::map<std::string, IndependentValidationObservation> observed;
    for (const auto &sample : request.observed_samples) {
        if (sample.key.lane != "calibration" && sample.key.lane != "held_out")
            add_error(output.result, output.report, "IV1_SAMPLE_LANE_INVALID",
                      "sample lane must be calibration or held_out", "/observed_samples/lane");
        if (sample.key.scenario_id.empty() || sample.key.subject_id.empty() ||
            sample.key.hardware_scope.empty() || sample.key.metric_kind.empty() ||
            sample.key.unit.empty())
            add_error(output.result, output.report, "IV1_SAMPLE_IDENTITY_INCOMPLETE",
                      "sample identity fields are required", "/observed_samples");
        if (sample.key.scenario_id != request.manifest.scenario_id)
            add_error(output.result, output.report, "IV1_SAMPLE_SCENARIO_MISMATCH",
                      "sample scenario_id does not match the frozen validation scenario",
                      sample.observation_id);
        if (sample.key.hardware_scope != request.manifest.hardware_scope)
            add_error(output.result, output.report, "IV1_SAMPLE_HARDWARE_MISMATCH",
                      "sample hardware scope does not match the frozen validation scope",
                      sample.observation_id);
        if (sample.key.profile_id.empty())
            add_error(output.result, output.report, "IV1_SAMPLE_PROFILE_REQUIRED",
                      "sample profile must bind to a frozen device or network profile",
                      sample.observation_id);
        else if (!profile_matches_layer(request.manifest, sample.key.metric_kind,
                                        sample.key.profile_id))
            add_error(output.result, output.report, "IV1_SAMPLE_PROFILE_MISMATCH",
                      "sample profile does not match the metric budget layer",
                      sample.observation_id);
        if (!sample_unit_is_canonical(request.manifest, sample.key.metric_kind, sample.key.unit))
            add_error(output.result, output.report, "IV1_SAMPLE_UNIT_NONCANONICAL",
                      "sample unit must use the canonical unit for its metric dimension",
                      sample.observation_id);
        if (!sample_percentile_matches_manifest(request.manifest, sample.key))
            add_error(output.result, output.report, "IV1_SAMPLE_PERCENTILE_MISMATCH",
                      "sample percentile does not match the frozen metric requirement",
                      sample.observation_id);
        if (!std::isfinite(sample.value))
            add_error(output.result, output.report, "IV1_SAMPLE_NONFINITE_OBSERVED",
                      "observed value must be finite", "/observed_samples/value");
        if (sample.observation_id.empty())
            add_error(output.result, output.report, "IV1_OBSERVATION_ID_REQUIRED",
                      "observation_id is required for stable matching",
                      "/observed_samples/observation_id");
        if (sample.source_object_id.empty() || !run_bound_evidence ||
            !evidence_result.result.succeeded() ||
            !evidence_object_known(request.evidence.objects, sample.source_object_id) ||
            !evidence_object_bound_to_asset(request.evidence, sample.source_object_id,
                                            sample.asset_id, sample.key.metric_kind))
            add_error(output.result, output.report, "IV1_OBSERVATION_SOURCE_UNBOUND",
                      "observed sample must reference a verified run-bound evidence object",
                      sample.observation_id);
        if (!observation_ids.insert(sample.observation_id).second)
            add_error(output.result, output.report, "IV1_OBSERVATION_ID_DUPLICATE",
                      "observation_id is duplicated across lanes", sample.observation_id);
        const auto asset = assets_by_id.find(sample.asset_id);
        const bool calibration_lane = sample.key.lane == "calibration";
        const auto &declared_bindings =
            calibration_lane ? calibration_asset_bindings : held_out_asset_bindings;
        const auto declared = declared_bindings.find(sample.asset_id);
        if (declared == declared_bindings.end()) {
            add_error(output.result, output.report,
                      calibration_lane ? "IV1_CALIBRATION_ASSET_UNBOUND"
                                       : "IV1_HELD_OUT_ASSET_UNBOUND",
                      "sample is not bound to a frozen lane asset", sample.asset_id);
        } else if (asset == assets_by_id.end()) {
            add_error(output.result, output.report, "IV1_SAMPLE_ASSET_NOT_FOUND",
                      "sample asset is absent from the evidence bundle", sample.asset_id);
        } else {
            const auto *asset_record = asset->second;
            if (asset_record->sha256 != declared->second)
                add_error(output.result, output.report, "IV1_SAMPLE_ASSET_DIGEST_MISMATCH",
                          "sample asset digest does not match the frozen lane binding",
                          sample.asset_id);
            const auto expected_purpose = calibration_lane
                                              ? CalibrationAssetPurpose::Calibration
                                              : CalibrationAssetPurpose::HeldOutValidation;
            if (asset_record->purpose != expected_purpose)
                add_error(output.result, output.report, "IV1_SAMPLE_ASSET_LANE_MISMATCH",
                          "sample asset purpose does not match its sample lane", sample.asset_id);
            if (asset_record->observed_unit != sample.key.unit)
                add_error(output.result, output.report, "IV1_SAMPLE_UNIT_ASSET_MISMATCH",
                          "sample unit does not match the authenticated asset observed_unit",
                          sample.observation_id);
            if ((real_authenticated(*asset_record) || real_held_out_authenticated(*asset_record)) &&
                !asset_scope_matches_sample(request.manifest, *asset_record, sample.key))
                add_error(output.result, output.report, "IV1_SAMPLE_ASSET_SCOPE_MISMATCH",
                          "sample metric does not match the asset subsystem and fit scope",
                          sample.observation_id);
            if ((real_authenticated(*asset_record) || real_held_out_authenticated(*asset_record)) &&
                !asset_observed_metric_matches(*asset_record, sample.key.metric_kind))
                add_error(output.result, output.report, "IV1_SAMPLE_ASSET_METRIC_MISMATCH",
                          "sample metric is not an authenticated observed asset field",
                          sample.observation_id);
            if (!region_matches(asset_record->valid_regime, sample.key.operating_region))
                add_error(output.result, output.report, "IV1_SAMPLE_OPERATING_REGION_MISMATCH",
                          "sample operating region is outside the asset valid_regime",
                          sample.observation_id);
            const auto authenticated = authenticated_observations.find(sample.asset_id);
            if ((real_authenticated(*asset_record) || real_held_out_authenticated(*asset_record)) &&
                (authenticated == authenticated_observations.end() ||
                 authenticated->second.find(sample.observation_id) == authenticated->second.end() ||
                 !authenticated_observation_matches(authenticated->second, sample) ||
                 !authenticated_observation_link_matches(
                     request.evidence, sample.asset_id, sample.source_object_id,
                     sample.key.metric_kind, sample.observation_id, authenticated->second,
                     authenticated->second.at(sample.observation_id))))
                add_error(
                    output.result, output.report, "IV1_OBSERVATION_CONTENT_UNBOUND",
                    "observed sample identity, value, and evidence link must match authenticated "
                    "asset content",
                    sample.observation_id);
        }
        const auto key = sample_match_identity(sample.key, sample.observation_id);
        if (!observed.emplace(key, sample).second)
            add_error(output.result, output.report, "IV1_SAMPLE_DUPLICATE",
                      "stable sample identity is duplicated", key);
    }
    std::map<std::string, IndependentValidationSimulation> simulated;
    for (const auto &sample : request.simulated_samples) {
        if (!std::isfinite(sample.value))
            add_error(output.result, output.report, "IV1_SAMPLE_NONFINITE_SIMULATED",
                      "simulated value must be finite", "/simulated_samples/value");
        if (sample.key.scenario_id != request.manifest.scenario_id)
            add_error(output.result, output.report, "IV1_SAMPLE_SCENARIO_MISMATCH",
                      "simulated sample scenario_id does not match the frozen validation scenario",
                      sample.source_object_id);
        if (sample.key.hardware_scope != request.manifest.hardware_scope)
            add_error(output.result, output.report, "IV1_SAMPLE_HARDWARE_MISMATCH",
                      "simulated sample hardware scope does not match the frozen validation scope",
                      sample.source_object_id);
        if (sample.key.profile_id.empty())
            add_error(output.result, output.report, "IV1_SAMPLE_PROFILE_REQUIRED",
                      "simulated sample profile must bind to a frozen profile",
                      sample.source_object_id);
        else if (!profile_matches_layer(request.manifest, sample.key.metric_kind,
                                        sample.key.profile_id))
            add_error(output.result, output.report, "IV1_SAMPLE_PROFILE_MISMATCH",
                      "simulated sample profile does not match the metric budget layer",
                      sample.source_object_id);
        if (!sample_unit_is_canonical(request.manifest, sample.key.metric_kind, sample.key.unit))
            add_error(output.result, output.report, "IV1_SAMPLE_UNIT_NONCANONICAL",
                      "simulated sample unit must use the canonical unit for its metric dimension",
                      sample.source_object_id);
        if (!sample_percentile_matches_manifest(request.manifest, sample.key))
            add_error(output.result, output.report, "IV1_SAMPLE_PERCENTILE_MISMATCH",
                      "simulated sample percentile does not match the frozen metric requirement",
                      sample.observation_id);
        if (sample.observation_id.empty())
            add_error(output.result, output.report, "IV1_OBSERVATION_ID_REQUIRED",
                      "simulated sample observation_id is required for stable matching",
                      "/simulated_samples/observation_id");
        if (sample.source_object_id.empty() || !run_bound_evidence ||
            !evidence_result.result.succeeded() ||
            !evidence_object_known(request.evidence.objects, sample.source_object_id) ||
            !simulation_value_matches_run_output(request, sample, assets_by_id))
            add_error(output.result, output.report, "IV1_SIMULATION_SOURCE_UNBOUND",
                      "simulated sample must match a verified run-bound request metric output",
                      sample.observation_id);
        const auto key = sample_match_identity(sample.key, sample.observation_id);
        if (!simulated.emplace(key, sample).second)
            add_error(output.result, output.report, "IV1_SAMPLE_DUPLICATE",
                      "stable simulated sample identity is duplicated", key);
    }

    std::map<std::string, std::vector<double>> relative_errors;
    std::map<std::string, std::vector<double>> absolute_errors;
    std::map<std::string, std::vector<std::pair<std::string, double>>> sample_errors;
    std::map<std::string, std::uint64_t> matched_counts;
    std::map<std::string, std::uint64_t> total_observed_counts;
    std::map<std::string, IndependentValidationSampleKey> group_keys;
    std::vector<std::string> comparison_records;
    for (const auto &entry : observed) {
        const auto &observation = entry.second;
        const std::string group = metric_group_key(observation.key);
        ++total_observed_counts[group];
        group_keys.emplace(group, observation.key);
        const auto simulation = simulated.find(entry.first);
        std::ostringstream comparison;
        comparison << entry.first << '\n'
                   << observation.asset_id << '\n'
                   << observation.observation_id << '\n'
                   << observation.source_object_id << '\n'
                   << number(observation.input) << '\n'
                   << number(observation.value);
        if (simulation == simulated.end()) {
            comparison << "\n<missing>";
            comparison_records.push_back(comparison.str());
        } else {
            comparison << '\n'
                       << simulation->second.observation_id << '\n'
                       << simulation->second.source_object_id << '\n'
                       << number(simulation->second.value);
            comparison_records.push_back(comparison.str());
        }
        if (simulation == simulated.end()) {
            for (const auto &candidate : request.simulated_samples) {
                const auto &key = candidate.key;
                if (key.scenario_id == observation.key.scenario_id &&
                    key.subject_id == observation.key.subject_id &&
                    key.hardware_scope == observation.key.hardware_scope &&
                    key.metric_kind == observation.key.metric_kind &&
                    key.lane == observation.key.lane &&
                    key.profile_id == observation.key.profile_id &&
                    key.operating_region == observation.key.operating_region &&
                    key.unit != observation.key.unit) {
                    add_error(output.result, output.report, "IV1_SAMPLE_UNIT_MISMATCH",
                              "observed and simulated sample units differ", entry.first);
                    break;
                }
            }
            sample_errors[group].push_back({observation.observation_id.empty()
                                                ? observation.key.subject_id
                                                : observation.observation_id,
                                            std::numeric_limits<double>::infinity()});
            add_error(output.result, output.report, "IV1_SAMPLE_MISSING_SIMULATION",
                      "observed sample has no simulation match", entry.first);
            continue;
        }
        const auto &obs = entry.second;
        const double absolute = std::abs(obs.value - simulation->second.value);
        const double denominator = std::abs(obs.value);
        const double relative = denominator <= 1.0e-12 ? absolute : absolute / denominator;
        if (!std::isfinite(absolute) || !std::isfinite(relative)) {
            add_error(output.result, output.report, "IV1_ERROR_NONFINITE",
                      "computed error is non-finite", entry.first);
            continue;
        }
        relative_errors[group].push_back(relative);
        absolute_errors[group].push_back(absolute);
        sample_errors[group].push_back(
            {obs.observation_id.empty() ? obs.key.subject_id : obs.observation_id, relative});
        ++matched_counts[group];
    }
    for (const auto &metric : request.manifest.metric_definitions) {
        for (const auto &group_entry : relative_errors) {
            const auto &group_key = group_keys.at(group_entry.first);
            if (group_key.metric_kind != metric)
                continue;
            IndependentValidationMetricResult metric_result;
            metric_result.metric_kind = metric;
            metric_result.hardware_scope = group_key.hardware_scope;
            metric_result.unit = group_key.unit;
            metric_result.lane = group_key.lane;
            metric_result.profile_id = group_key.profile_id;
            metric_result.operating_region = group_key.operating_region;
            metric_result.percentile = group_key.percentile;
            metric_result.layer =
                request.manifest.budget_layers.find(metric) == request.manifest.budget_layers.end()
                    ? std::string()
                    : request.manifest.budget_layers.at(metric);
            metric_result.sample_count = matched_counts[group_entry.first];
            const auto total_count = total_observed_counts[group_entry.first];
            metric_result.coverage = total_count == 0
                                         ? 0.0
                                         : static_cast<double>(metric_result.sample_count) /
                                               static_cast<double>(total_count);
            const auto &rel = group_entry.second;
            const auto &abs = absolute_errors[group_entry.first];
            metric_result.mean_absolute_error =
                std::accumulate(abs.begin(), abs.end(), 0.0) / static_cast<double>(abs.size());
            metric_result.absolute_error = metric_result.mean_absolute_error;
            metric_result.relative_error =
                std::accumulate(rel.begin(), rel.end(), 0.0) / static_cast<double>(rel.size());
            metric_result.p95_relative_error = p95(rel);
            metric_result.maximum_relative_error = *std::max_element(rel.begin(), rel.end());
            metric_result.error_budget =
                request.manifest.error_budgets.find(metric) == request.manifest.error_budgets.end()
                    ? 0.0
                    : request.manifest.error_budgets.at(metric);
            const auto minimum_count = request.manifest.minimum_sample_counts.find(metric);
            metric_result.passed =
                metric_result.sample_count >=
                    (minimum_count == request.manifest.minimum_sample_counts.end()
                         ? 0U
                         : minimum_count->second) &&
                metric_result.p95_relative_error <= metric_result.error_budget &&
                metric_result.maximum_relative_error <= metric_result.error_budget;
            for (const auto &sample_error : sample_errors[group_entry.first])
                if (sample_error.second > metric_result.error_budget)
                    metric_result.failed_sample_ids.push_back(sample_error.first);
            std::sort(metric_result.failed_sample_ids.begin(),
                      metric_result.failed_sample_ids.end());
            if (!metric_result.passed && metric_result.failed_sample_ids.empty())
                metric_result.failed_sample_ids.push_back(group_entry.first);
            output.report.metrics.push_back(std::move(metric_result));
        }
    }
    for (const auto &metric : request.manifest.metric_definitions) {
        const bool present =
            std::any_of(output.report.metrics.begin(), output.report.metrics.end(),
                        [&metric](const auto &item) {
                            return item.metric_kind == metric && item.lane == "held_out";
                        });
        if (!present)
            add_error(output.result, output.report, "IV1_METRIC_NO_HELD_OUT_SAMPLES",
                      "metric has no matched held-out samples", metric);
    }

    if (request.metrics_report != nullptr) {
        output.report.metrics_artifact_identity =
            sha256_content(Core::to_json(*request.metrics_report));
        if (request.metrics_report->run_id != request.manifest.run_manifest.run_id)
            add_error(output.result, output.report, "IV1_METRICS_RUN_ID_MISMATCH",
                      "metrics artifact is not bound to the validation run",
                      "/metrics_report/run_id");
        if (!same_provenance(request.metrics_report->trace_provenance,
                             request.manifest.run_manifest.provenance))
            add_error(output.result, output.report, "IV1_METRICS_PROVENANCE_MISMATCH",
                      "metrics provenance does not match the run manifest",
                      "/metrics_report/provenance");
    }
    if (request.validation_report != nullptr) {
        output.report.validation_artifact_identity =
            sha256_content(Core::to_json(*request.validation_report));
        if (request.validation_report->run_id != request.manifest.run_manifest.run_id)
            add_error(output.result, output.report, "IV1_VALIDATION_RUN_ID_MISMATCH",
                      "validation artifact is not bound to the validation run",
                      "/validation_report/run_id");
        if (!same_provenance(request.validation_report->trace_provenance,
                             request.manifest.run_manifest.provenance))
            add_error(output.result, output.report, "IV1_VALIDATION_PROVENANCE_MISMATCH",
                      "validation provenance does not match the run manifest",
                      "/validation_report/provenance");
    }
    if (request.execution_envelope != nullptr) {
        output.report.execution_envelope_identity =
            sha256_content(Core::to_json(*request.execution_envelope));
        if (request.execution_envelope->run_id != request.manifest.run_manifest.run_id)
            add_error(output.result, output.report, "IV1_ENVELOPE_RUN_ID_MISMATCH",
                      "execution envelope is not bound to the validation run",
                      "/execution_envelope/run_id");
        if (!same_provenance(request.execution_envelope->trace_provenance,
                             request.manifest.run_manifest.provenance))
            add_error(output.result, output.report, "IV1_ENVELOPE_PROVENANCE_MISMATCH",
                      "execution envelope provenance does not match the run manifest",
                      "/execution_envelope/provenance");
        if (request.execution_envelope->trace_package_id !=
                request.manifest.run_manifest.package_id ||
            request.execution_envelope->trace_package_experiment_id !=
                request.manifest.run_manifest.experiment_id ||
            request.execution_envelope->trace_package_physical_run_id !=
                request.manifest.run_manifest.physical_run_id)
            add_error(output.result, output.report, "IV1_ENVELOPE_PACKAGE_MISMATCH",
                      "execution envelope package identity does not match the run manifest",
                      "/execution_envelope/trace_package_id");
    }

    std::sort(output.report.metrics.begin(), output.report.metrics.end(),
              [](const auto &lhs, const auto &rhs) {
                  return metric_sort_key(lhs) < metric_sort_key(rhs);
              });
    const bool all_budgets_passed =
        !output.report.metrics.empty() &&
        std::all_of(
            output.report.metrics.begin(), output.report.metrics.end(),
            [](const auto &metric) { return metric.lane != "held_out" || metric.passed; }) &&
        std::all_of(request.manifest.metric_definitions.begin(),
                    request.manifest.metric_definitions.end(), [&](const auto &metric) {
                        return std::any_of(output.report.metrics.begin(),
                                           output.report.metrics.end(), [&](const auto &item) {
                                               return item.metric_kind == metric &&
                                                      item.lane == "held_out" && item.passed;
                                           });
                    });
    const bool all_held_out_scopes_calibrated =
        std::all_of(observed.begin(), observed.end(), [&](const auto &entry) {
            const auto &sample = entry.second;
            if (sample.key.lane != "held_out")
                return true;
            // Calibration coverage is a per-metric scope, not a global
            // "some calibration asset exists" flag.  Require an actual
            // calibration-lane observation with the same metric, unit,
            // percentile, profile and operating region.
            return std::any_of(
                request.evidence.assets.begin(), request.evidence.assets.end(),
                [&](const auto &asset) {
                    const auto calibration_binding =
                        calibration_asset_bindings.find(asset.asset_id);
                    if (calibration_binding == calibration_asset_bindings.end() ||
                        calibration_binding->second != asset.sha256)
                        return false;
                    if (!real_authenticated(asset) ||
                        asset.hardware_environment != request.manifest.hardware_scope ||
                        asset.observed_unit != sample.key.unit ||
                        !asset_scope_matches_sample(request.manifest, asset, sample.key) ||
                        !asset_observed_metric_matches(asset, sample.key.metric_kind) ||
                        !region_matches(asset.valid_regime, sample.key.operating_region))
                        return false;
                    const auto calibration_sample = std::find_if(
                        observed.begin(), observed.end(), [&](const auto &calibration_entry) {
                            const auto &calibration = calibration_entry.second;
                            return calibration.key.lane == "calibration" &&
                                   calibration.asset_id == asset.asset_id &&
                                   calibration.key.scenario_id == sample.key.scenario_id &&
                                   calibration.key.hardware_scope == sample.key.hardware_scope &&
                                   calibration.key.metric_kind == sample.key.metric_kind &&
                                   calibration.key.unit == sample.key.unit &&
                                   calibration.key.profile_id == sample.key.profile_id &&
                                   calibration.key.percentile == sample.key.percentile &&
                                   calibration.key.operating_region == sample.key.operating_region;
                        });
                    if (calibration_sample == observed.end())
                        return false;
                    if (request.metrics_report == nullptr)
                        return false;
                    return report_profile_asset_lineage_matches(
                        request.manifest, sample.key.metric_kind, sample.key.profile_id,
                        asset.asset_id, calibration_sample->second.key.subject_id,
                        *request.metrics_report);
                });
        });
    const bool real_assets =
        has_real_calibration && has_real_held_out && all_held_out_scopes_calibrated;
    if (real_assets && all_budgets_passed && output.result.errors.empty()) {
        output.report.effective_claim_scope = kClaimHeldOutValidation;
    } else if (has_real_calibration && !has_real_held_out && output.result.errors.empty()) {
        output.report.effective_claim_scope = kClaimCalibratedPrediction;
        output.report.downgrade_reasons.push_back("independent held-out real asset is unavailable");
    } else if (!real_assets && request.manifest.run_manifest.provenance.source_mode ==
                                   Core::TraceSourceMode::CompatibilityHarnessTrace) {
        output.report.effective_claim_scope = kClaimCompatibilityCrossCheck;
        output.report.downgrade_reasons.push_back(
            "compatibility harness evidence is not calibration ground truth");
    } else if (!real_assets && request.manifest.run_manifest.provenance.source_mode ==
                                   Core::TraceSourceMode::SyntheticTrace) {
        output.report.effective_claim_scope = kClaimSyntheticConsistency;
        output.report.downgrade_reasons.push_back(
            "synthetic evidence cannot support real-system fidelity");
    } else {
        output.report.effective_claim_scope = kClaimAwaitingCalibration;
        output.report.downgrade_reasons.push_back(
            "authenticated real calibration and held-out assets are unavailable");
    }
    if (!all_budgets_passed)
        output.report.downgrade_reasons.push_back("one or more independent error budgets failed");
    if (!output.result.errors.empty()) {
        output.report.effective_claim_scope = kClaimAwaitingCalibration;
        output.result.status = Core::ResultStatus::Rejected;
    }
    // CA-1 remains the authority for the evidence grade.  IV-1 may narrow a
    // CA-1 result after independent comparison, but can never promote it.
    if (output.report.effective_claim_scope == kClaimHeldOutValidation &&
        ca_claim.effective_scope != kClaimHeldOutValidation)
        output.report.effective_claim_scope = ca_claim.effective_scope;
    if (ca_claim.effective_scope == kClaimSyntheticConsistency ||
        ca_claim.effective_scope == kClaimCompatibilityCrossCheck)
        output.report.effective_claim_scope = ca_claim.effective_scope;
    if (ca_claim.effective_scope == kClaimAwaitingCalibration)
        output.report.effective_claim_scope = kClaimAwaitingCalibration;
    // This repository currently has no authenticated real GPU/network assets.
    // Keep the effective IV-1 conclusion at the conservative gate even when
    // synthetic or compatibility checks themselves are internally consistent.
    if (!has_real_calibration)
        output.report.effective_claim_scope = kClaimAwaitingCalibration;
    if (!output.result.errors.empty())
        output.report.effective_claim_scope = kClaimAwaitingCalibration;
    if (!request.manifest.requested_claim_scope.empty() &&
        claim_scope_rank(output.report.effective_claim_scope) >
            claim_scope_rank(request.manifest.requested_claim_scope)) {
        output.report.effective_claim_scope = request.manifest.requested_claim_scope;
        output.report.downgrade_reasons.push_back(
            "effective_scope_capped_by_independent_manifest_request");
    }
    output.report.passed = output.result.succeeded() && all_budgets_passed && real_assets &&
                           output.report.effective_claim_scope == kClaimHeldOutValidation;
    if (!output.report.passed && output.result.succeeded())
        output.result.status = Core::ResultStatus::Rejected;
    std::sort(comparison_records.begin(), comparison_records.end());
    std::ostringstream comparison_canonical;
    for (const auto &record : comparison_records)
        comparison_canonical << record.size() << ':' << record << '\n';
    output.report.sample_set_identity = sha256_content(comparison_canonical.str());
    std::sort(output.report.errors.begin(), output.report.errors.end());
    std::sort(output.report.downgrade_reasons.begin(), output.report.downgrade_reasons.end());
    output.report.report_id = independent_validation_report_identity(output.report);
    return output;
}

std::string independent_validation_report_identity(const IndependentValidationReport &report) {
    std::ostringstream out;
    out << report.schema_version << '\n'
        << report.validation_id << '\n'
        << report.validation_manifest_identity << '\n'
        << report.sample_set_identity << '\n'
        << report.run_id << '\n'
        << report.run_manifest_identity << '\n'
        << report.calibration_workflow_identity << '\n'
        << asset_pairs_canonical(report.calibration_asset_ids, report.calibration_asset_sha256)
        << '\n'
        << asset_pairs_canonical(report.held_out_asset_ids, report.held_out_asset_sha256) << '\n'
        << report.metrics_artifact_identity << '\n'
        << report.validation_artifact_identity << '\n'
        << report.execution_envelope_identity << '\n'
        << report.profile_identity << '\n'
        << Core::to_json(report.provenance) << '\n'
        << report.effective_claim_scope << '\n'
        << (report.passed ? "true" : "false") << '\n';
    std::vector<std::string> metrics;
    for (const auto &metric : report.metrics)
        metrics.push_back(to_json(metric));
    std::sort(metrics.begin(), metrics.end());
    for (const auto &metric : metrics)
        out << metric << '\n';
    auto append_list = [&out](const std::string &tag, const std::vector<std::string> &values) {
        std::vector<std::string> sorted_values = values;
        std::sort(sorted_values.begin(), sorted_values.end());
        out << tag.size() << ':' << tag << sorted_values.size() << ';';
        for (const auto &value : sorted_values)
            out << value.size() << ':' << value;
    };
    append_list("errors", report.errors);
    append_list("downgrade_reasons", report.downgrade_reasons);
    return sha256_content(out.str());
}

std::string to_json(const IndependentValidationManifest &manifest) {
    auto sorted = [](std::vector<std::string> values) {
        std::sort(values.begin(), values.end());
        return values;
    };
    const auto calibration_pairs =
        sorted_asset_pairs(manifest.calibration_asset_ids, manifest.calibration_asset_sha256);
    const auto held_out_pairs =
        sorted_asset_pairs(manifest.held_out_asset_ids, manifest.held_out_asset_sha256);
    const auto metric_definitions = sorted(manifest.metric_definitions);
    std::ostringstream out;
    out << "{\"schema_version\":" << quote(manifest.schema_version)
        << ",\"validation_id\":" << quote(manifest.validation_id)
        << ",\"run_manifest\":" << to_json(manifest.run_manifest)
        << ",\"run_manifest_identity\":" << quote(run_manifest_identity(manifest.run_manifest))
        << ",\"hardware_scope\":" << quote(manifest.hardware_scope)
        << ",\"topology_summary\":" << quote(manifest.topology_summary)
        << ",\"trace_summary\":" << quote(manifest.trace_summary)
        << ",\"parameter_summary\":" << quote(manifest.parameter_summary)
        << ",\"configuration_summary\":" << quote(manifest.configuration_summary)
        << ",\"device_profile_id\":" << quote(manifest.device_profile_id)
        << ",\"device_profile_sha256\":" << quote(manifest.device_profile_sha256)
        << ",\"network_profile_id\":" << quote(manifest.network_profile_id)
        << ",\"network_profile_sha256\":" << quote(manifest.network_profile_sha256)
        << ",\"time_unit\":" << quote(manifest.time_unit)
        << ",\"byte_unit\":" << quote(manifest.byte_unit)
        << ",\"scenario_id\":" << quote(manifest.scenario_id)
        << ",\"sample_match_rule\":" << quote(manifest.sample_match_rule)
        << ",\"deterministic_seed\":" << manifest.deterministic_seed
        << ",\"deterministic_parameters\":" << quote(manifest.deterministic_parameters)
        << ",\"generation_command\":" << quote(manifest.generation_command)
        << ",\"tool_version\":" << quote(manifest.tool_version)
        << ",\"requested_claim_scope\":" << quote(manifest.requested_claim_scope)
        << ",\"frozen\":" << (manifest.frozen ? "true" : "false") << ",\"timing_boundaries\":{";
    bool first_boundary = true;
    for (const auto &boundary : manifest.timing_boundaries) {
        if (!first_boundary)
            out << ',';
        first_boundary = false;
        out << quote(boundary.first) << ':' << quote(boundary.second);
    }
    out << "},\"calibration_asset_ids\":[";
    for (std::size_t i = 0; i < calibration_pairs.size(); ++i) {
        if (i)
            out << ',';
        out << quote(calibration_pairs[i].first);
    }
    out << "],\"calibration_asset_sha256\":[";
    for (std::size_t i = 0; i < calibration_pairs.size(); ++i) {
        if (i)
            out << ',';
        out << quote(calibration_pairs[i].second);
    }
    out << "],\"held_out_asset_ids\":[";
    for (std::size_t i = 0; i < held_out_pairs.size(); ++i) {
        if (i)
            out << ',';
        out << quote(held_out_pairs[i].first);
    }
    out << "],\"held_out_asset_sha256\":[";
    for (std::size_t i = 0; i < held_out_pairs.size(); ++i) {
        if (i)
            out << ',';
        out << quote(held_out_pairs[i].second);
    }
    out << "],\"metric_definitions\":[";
    for (std::size_t i = 0; i < metric_definitions.size(); ++i) {
        if (i)
            out << ',';
        out << quote(metric_definitions[i]);
    }
    out << "],\"error_budgets\":{";
    bool first = true;
    for (const auto &entry : manifest.error_budgets) {
        if (!first)
            out << ',';
        first = false;
        out << quote(entry.first) << ':' << number(entry.second);
    }
    out << "},\"budget_layers\":{";
    first = true;
    for (const auto &entry : manifest.budget_layers) {
        if (!first)
            out << ',';
        first = false;
        out << quote(entry.first) << ':' << quote(entry.second);
    }
    out << "},\"minimum_sample_counts\":{";
    first = true;
    for (const auto &entry : manifest.minimum_sample_counts) {
        if (!first)
            out << ',';
        first = false;
        out << quote(entry.first) << ':' << entry.second;
    }
    out << "},\"required_percentiles\":{";
    first = true;
    for (const auto &entry : manifest.required_percentiles) {
        if (!first)
            out << ',';
        first = false;
        out << quote(entry.first) << ':' << entry.second;
    }
    out << "},\"manifest_identity\":" << quote(independent_validation_manifest_identity(manifest))
        << "}";
    return out.str();
}

std::string to_json(const IndependentValidationMetricResult &metric) {
    std::ostringstream out;
    out << "{\"metric_kind\":" << quote(metric.metric_kind) << ",\"layer\":" << quote(metric.layer)
        << ",\"unit\":" << quote(metric.unit) << ",\"lane\":" << quote(metric.lane)
        << ",\"hardware_scope\":" << quote(metric.hardware_scope)
        << ",\"profile_id\":" << quote(metric.profile_id) << ",\"operating_region\":{";
    bool first_region = true;
    for (const auto &entry : metric.operating_region) {
        if (!first_region)
            out << ',';
        first_region = false;
        out << quote(entry.first) << ':' << quote(entry.second);
    }
    out << "}"
        << ",\"sample_count\":" << metric.sample_count << ",\"percentile\":" << metric.percentile
        << ",\"coverage\":" << number(metric.coverage)
        << ",\"absolute_error\":" << number(metric.absolute_error)
        << ",\"relative_error\":" << number(metric.relative_error)
        << ",\"mae\":" << number(metric.mean_absolute_error)
        << ",\"p95_relative_error\":" << number(metric.p95_relative_error)
        << ",\"maximum_relative_error\":" << number(metric.maximum_relative_error)
        << ",\"error_budget\":" << number(metric.error_budget)
        << ",\"denominator_policy\":" << quote(metric.denominator_policy)
        << ",\"passed\":" << (metric.passed ? "true" : "false") << ",\"failed_sample_ids\":[";
    for (std::size_t i = 0; i < metric.failed_sample_ids.size(); ++i) {
        if (i)
            out << ',';
        out << quote(metric.failed_sample_ids[i]);
    }
    out << "]}";
    return out.str();
}

std::string to_json(const IndependentValidationReport &report) {
    std::ostringstream out;
    out << "{\"schema_version\":" << quote(report.schema_version)
        << ",\"report_id\":" << quote(report.report_id)
        << ",\"validation_id\":" << quote(report.validation_id)
        << ",\"validation_manifest_identity\":" << quote(report.validation_manifest_identity)
        << ",\"sample_set_identity\":" << quote(report.sample_set_identity)
        << ",\"run_id\":" << quote(report.run_id)
        << ",\"run_manifest_identity\":" << quote(report.run_manifest_identity)
        << ",\"calibration_workflow_identity\":" << quote(report.calibration_workflow_identity)
        << ",\"metrics_artifact_identity\":" << quote(report.metrics_artifact_identity)
        << ",\"validation_artifact_identity\":" << quote(report.validation_artifact_identity)
        << ",\"execution_envelope_identity\":" << quote(report.execution_envelope_identity)
        << ",\"profile_identity\":" << quote(report.profile_identity)
        << ",\"provenance\":{\"source_mode\":"
        << quote(Core::to_string(report.provenance.source_mode))
        << ",\"calibration_level\":" << quote(Core::to_string(report.provenance.calibration_level))
        << ",\"allowed_claim_scope\":"
        << quote(Core::to_string(report.provenance.allowed_claim_scope))
        << ",\"source_id\":" << quote(report.provenance.source_id)
        << ",\"generation_path\":" << quote(report.provenance.generation_path)
        << ",\"capture_or_generation_time\":" << quote(report.provenance.capture_or_generation_time)
        << ",\"upstream_tooling\":" << quote(report.provenance.upstream_tooling)
        << ",\"trace_kind\":" << quote(report.provenance.trace_kind) << ",\"notes\":[";
    for (std::size_t i = 0; i < report.provenance.notes.size(); ++i) {
        if (i)
            out << ',';
        out << quote(report.provenance.notes[i]);
    }
    out << "]}"
        << ",\"effective_claim_scope\":" << quote(report.effective_claim_scope)
        << ",\"calibration_asset_ids\":[";
    for (std::size_t i = 0; i < report.calibration_asset_ids.size(); ++i) {
        if (i)
            out << ',';
        out << quote(report.calibration_asset_ids[i]);
    }
    out << "],\"calibration_asset_sha256\":[";
    for (std::size_t i = 0; i < report.calibration_asset_sha256.size(); ++i) {
        if (i)
            out << ',';
        out << quote(report.calibration_asset_sha256[i]);
    }
    out << "],\"held_out_asset_ids\":[";
    for (std::size_t i = 0; i < report.held_out_asset_ids.size(); ++i) {
        if (i)
            out << ',';
        out << quote(report.held_out_asset_ids[i]);
    }
    out << "],\"held_out_asset_sha256\":[";
    for (std::size_t i = 0; i < report.held_out_asset_sha256.size(); ++i) {
        if (i)
            out << ',';
        out << quote(report.held_out_asset_sha256[i]);
    }
    out << "],\"passed\":" << (report.passed ? "true" : "false") << ",\"metrics\":[";
    for (std::size_t i = 0; i < report.metrics.size(); ++i) {
        if (i)
            out << ',';
        out << to_json(report.metrics[i]);
    }
    out << "],\"downgrade_reasons\":[";
    for (std::size_t i = 0; i < report.downgrade_reasons.size(); ++i) {
        if (i)
            out << ',';
        out << quote(report.downgrade_reasons[i]);
    }
    out << "],\"errors\":[";
    for (std::size_t i = 0; i < report.errors.size(); ++i) {
        if (i)
            out << ',';
        out << quote(report.errors[i]);
    }
    out << "]}";
    return out.str();
}

} // namespace S8
} // namespace TileSim
