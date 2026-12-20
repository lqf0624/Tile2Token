#include "LayerCalibration.h"
#include "Core/JsonValue.h"
#include "Core/TextSupport.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace TileSim::Core::layer_calibration {

namespace {

std::string default_validation_baseline_package_path() {
    const char* env_path = std::getenv("TILESIM_VALIDATION_BASELINE_PACKAGE");
    if (env_path != nullptr && std::string(env_path).size() > 0) {
        return env_path;
    }
    return "docs/examples/validation/held_out_baselines.json";
}

} // namespace

std::string resolve_validation_lane(const TraceProvenance& provenance) {
    switch (provenance.source_mode) {
        case TraceSourceMode::RealTrace:
            if (provenance.calibration_level == CalibrationLevel::HeldOutValidated ||
                provenance.allowed_claim_scope == AllowedClaimScope::HeldOutValidation) {
                return "held_out_real_trace";
            }
            return "real_trace_calibration";
        case TraceSourceMode::SyntheticTrace:
            return "synthetic_consistency";
        case TraceSourceMode::CompatibilityHarnessTrace:
            return "compatibility_cross_check";
        case TraceSourceMode::Unknown:
            break;
    }
    return "unknown";
}

bool is_held_out_validation_lane(const TraceProvenance& provenance) {
    return provenance.source_mode == TraceSourceMode::RealTrace &&
           (provenance.calibration_level == CalibrationLevel::HeldOutValidated ||
            provenance.allowed_claim_scope == AllowedClaimScope::HeldOutValidation);
}

namespace {

ValidationBaselinePackage parse_validation_baseline_package(const std::string& path) {
    JsonValue root = JsonParser(read_text_file_or_throw(path)).parse();
    if (!root.is_object()) {
        throw std::runtime_error("validation baseline package root must be an object");
    }

    const JsonObject& obj = root.as_object();
    ValidationBaselinePackage package;
    package.package_id = get_string(obj, "package_id", "held_out_baselines");

    const auto manifests_it = obj.find("manifests");
    if (manifests_it == obj.end() || !manifests_it->second.is_array()) {
        return package;
    }

    for (const auto& manifest_value : manifests_it->second.as_array()) {
        if (!manifest_value.is_object()) {
            continue;
        }

        const JsonObject& manifest_obj = manifest_value.as_object();
        ValidationBaselineManifest manifest;
        manifest.manifest_id = get_string(manifest_obj, "manifest_id");
        manifest.validation_scope = get_string(manifest_obj, "validation_scope");
        manifest.trace_name = get_string(manifest_obj, "trace_name");
        manifest.trace_kind = get_string(manifest_obj, "trace_kind");
        manifest.source_mode = trace_source_mode_from_string(get_string(manifest_obj, "source_mode"));
        manifest.calibration_level = calibration_level_from_string(get_string(manifest_obj, "calibration_level"));
        manifest.allowed_claim_scope =
            allowed_claim_scope_from_string(get_string(manifest_obj, "allowed_claim_scope"));
        manifest.expected_end_to_end_latency_us =
            get_number(manifest_obj, "expected_end_to_end_latency_us", 0.0);
        manifest.latency_tolerance_us = get_number(manifest_obj, "latency_tolerance_us", 0.0);
        manifest.expected_runtime_event_count =
            static_cast<uint64_t>(get_number(manifest_obj, "expected_runtime_event_count", 0.0));
        manifest.expected_fabric_record_count =
            static_cast<uint64_t>(get_number(manifest_obj, "expected_fabric_record_count", 0.0));
        manifest.expected_device_task_count =
            static_cast<uint64_t>(get_number(manifest_obj, "expected_device_task_count", 0.0));
        manifest.expected_device_contention_delay_us =
            get_number(manifest_obj, "expected_device_contention_delay_us", 0.0);
        manifest.device_contention_tolerance_us =
            get_number(manifest_obj, "device_contention_tolerance_us", 0.0);
        manifest.expected_max_device_occupancy_ratio =
            get_number(manifest_obj, "expected_max_device_occupancy_ratio", 0.0);
        manifest.device_occupancy_tolerance =
            get_number(manifest_obj, "device_occupancy_tolerance", 0.0);
        manifest.expected_device_contention_calibration_min_samples =
            static_cast<uint64_t>(
                get_number(manifest_obj, "expected_device_contention_calibration_min_samples", 0.0));
        manifest.expected_memory_event_count =
            static_cast<uint64_t>(get_number(manifest_obj, "expected_memory_event_count", 0.0));
        manifest.expected_kv_eviction_event_count =
            static_cast<uint64_t>(get_number(manifest_obj, "expected_kv_eviction_event_count", 0.0));
        manifest.expected_evicted_request_count =
            static_cast<uint64_t>(get_number(manifest_obj, "expected_evicted_request_count", 0.0));
        manifest.expected_page_contention_event_count =
            static_cast<uint64_t>(get_number(manifest_obj, "expected_page_contention_event_count", 0.0));
        manifest.expected_total_kv_pages =
            static_cast<uint64_t>(get_number(manifest_obj, "expected_total_kv_pages", 0.0));
        manifest.expected_max_kv_pressure_ratio =
            get_number(manifest_obj, "expected_max_kv_pressure_ratio", 0.0);
        manifest.memory_pressure_tolerance =
            get_number(manifest_obj, "memory_pressure_tolerance", 0.0);
        manifest.expected_max_page_contention_ratio =
            get_number(manifest_obj, "expected_max_page_contention_ratio", 0.0);
        manifest.page_contention_tolerance =
            get_number(manifest_obj, "page_contention_tolerance", 0.0);
        manifest.expected_memory_hierarchy_calibration_min_samples =
            static_cast<uint64_t>(
                get_number(manifest_obj, "expected_memory_hierarchy_calibration_min_samples", 0.0));
        manifest.expected_fabric_backpressure_event_count =
            static_cast<uint64_t>(get_number(manifest_obj, "expected_fabric_backpressure_event_count", 0.0));
        manifest.expected_fabric_feedback_scheduler =
            get_string(manifest_obj, "expected_fabric_feedback_scheduler");
        manifest.expected_fabric_feedback_action =
            get_string(manifest_obj, "expected_fabric_feedback_action");
        manifest.expected_fabric_feedback_prefill_batch_limit =
            static_cast<uint64_t>(get_number(manifest_obj, "expected_fabric_feedback_prefill_batch_limit", 0.0));
        manifest.expected_fabric_feedback_application_min_s2_nodes =
            static_cast<uint64_t>(get_number(manifest_obj, "expected_fabric_feedback_application_min_s2_nodes", 0.0));
        manifest.expected_fabric_feedback_calibration_min_windows =
            static_cast<uint64_t>(get_number(manifest_obj, "expected_fabric_feedback_calibration_min_windows", 0.0));
        manifest.expected_production_trace_calibration_min_windows =
            static_cast<uint64_t>(
                get_number(manifest_obj, "expected_production_trace_calibration_min_windows", 0.0));
        manifest.expected_production_trace_calibration_min_windows_per_scope =
            static_cast<uint64_t>(get_number(
                manifest_obj,
                "expected_production_trace_calibration_min_windows_per_scope",
                0.0));
        manifest.required_calibration_inputs =
            get_string_array(manifest_obj, "required_calibration_inputs");
        package.manifests.push_back(manifest);
    }

    return package;
}

bool baseline_manifest_matches(const ValidationBaselineManifest& manifest,
                               const ValidationReport& report) {
    if (!manifest.validation_scope.empty() && manifest.validation_scope != report.validation_scope) {
        return false;
    }
    if (!manifest.trace_name.empty() && manifest.trace_name != report.trace_name) {
        return false;
    }
    if (!manifest.trace_kind.empty() && manifest.trace_kind != report.trace_provenance.trace_kind) {
        return false;
    }
    if (manifest.source_mode != TraceSourceMode::Unknown &&
        manifest.source_mode != report.trace_provenance.source_mode) {
        return false;
    }
    if (manifest.calibration_level != CalibrationLevel::Unknown &&
        manifest.calibration_level != report.trace_provenance.calibration_level) {
        return false;
    }
    if (manifest.allowed_claim_scope != AllowedClaimScope::Unknown &&
        manifest.allowed_claim_scope != report.trace_provenance.allowed_claim_scope) {
        return false;
    }
    return true;
}

} // namespace

ValidationBaselineLookupResult find_matching_validation_baseline(const ValidationReport& report) {
    ValidationBaselineLookupResult lookup;
    lookup.package_path = default_validation_baseline_package_path();

    if (lookup.package_path.empty()) {
        lookup.failure_detail = "No validation baseline package path was configured.";
        return lookup;
    }
    if (!std::filesystem::exists(lookup.package_path)) {
        lookup.failure_detail =
            "Validation baseline package was not found at " + lookup.package_path + ".";
        return lookup;
    }

    try {
        lookup.package = parse_validation_baseline_package(lookup.package_path);
        lookup.package_loaded = true;
    } catch (const std::exception& ex) {
        lookup.failure_detail =
            "Validation baseline package could not be parsed: " + std::string(ex.what());
        return lookup;
    }
    for (const auto& manifest : lookup.package.manifests) {
        if (baseline_manifest_matches(manifest, report)) {
            lookup.manifest = manifest;
            lookup.manifest_matched = true;
            return lookup;
        }
    }

    lookup.failure_detail =
        "No held-out validation manifest matched " + report.validation_scope + " / " + report.trace_name + ".";
    return lookup;
}

std::string join_with_comma(const std::vector<std::string>& values) {
    std::ostringstream out;
    for (size_t i = 0; i < values.size(); ++i) {
        if (i > 0) {
            out << ", ";
        }
        out << values[i];
    }
    return out.str();
}

namespace {

std::filesystem::path resolve_calibration_input_path(const std::string& package_path,
                                                     const std::string& input) {
    std::filesystem::path candidate(input);
    if (candidate.is_relative()) {
        candidate = std::filesystem::path(package_path).parent_path() / candidate;
    }
    return candidate;
}

} // namespace

bool calibration_inputs_exist(const std::string& package_path,
                              const std::vector<std::string>& calibration_inputs,
                              std::vector<std::string>* missing_inputs) {
    bool all_present = true;
    for (const auto& input : calibration_inputs) {
        const auto candidate = resolve_calibration_input_path(package_path, input);
        if (!std::filesystem::exists(candidate)) {
            all_present = false;
            if (missing_inputs != nullptr) {
                missing_inputs->push_back(input);
            }
        }
    }
    return all_present;
}

FabricFeedbackCalibrationEvidence inspect_fabric_feedback_calibration_inputs(
    const std::string& package_path,
    const std::vector<std::string>& calibration_inputs,
    const std::string& expected_scheduler,
    const std::string& expected_action) {
    FabricFeedbackCalibrationEvidence evidence;
    for (const auto& input : calibration_inputs) {
        const std::filesystem::path candidate = resolve_calibration_input_path(package_path, input);
        if (!std::filesystem::exists(candidate)) {
            continue;
        }

        JsonValue root = JsonParser(read_text_file_or_throw(candidate.string())).parse();
        if (!root.is_object()) {
            continue;
        }
        const JsonObject& obj = root.as_object();
        if (get_string(obj, "fit_scope") != "fabric_feedback_policy") {
            continue;
        }

        evidence.found_profile = true;
        const std::string default_scheduler = get_string(obj, "recommended_scheduler");
        const std::string default_action = get_string(obj, "recommended_action");
        auto windows_it = obj.find("observed_windows");
        if (windows_it == obj.end() || !windows_it->second.is_array()) {
            evidence.failure_detail =
                "Fabric feedback policy calibration profile did not declare observed_windows.";
            continue;
        }

        for (const auto& window_value : windows_it->second.as_array()) {
            if (!window_value.is_object()) {
                continue;
            }
            const JsonObject& window_obj = window_value.as_object();
            const std::string scheduler =
                get_string(window_obj, "recommended_scheduler", default_scheduler);
            const std::string action =
                get_string(window_obj, "recommended_action", default_action);
            const double delay_us = get_number(window_obj, "observed_backpressure_delay_us", 0.0);
            if ((expected_scheduler.empty() || scheduler == expected_scheduler) &&
                (expected_action.empty() || action == expected_action) &&
                delay_us > 0.0) {
                evidence.matching_window_count += 1;
            }
        }
    }
    if (!evidence.found_profile && evidence.failure_detail.empty()) {
        evidence.failure_detail =
            "No fabric_feedback_policy calibration profile was found in the matched calibration inputs.";
    }
    return evidence;
}

DeviceContentionCalibrationEvidence inspect_device_contention_calibration_inputs(
    const std::string& package_path,
    const std::vector<std::string>& calibration_inputs) {
    DeviceContentionCalibrationEvidence evidence;
    for (const auto& input : calibration_inputs) {
        const std::filesystem::path candidate = resolve_calibration_input_path(package_path, input);
        if (!std::filesystem::exists(candidate)) {
            continue;
        }

        JsonValue root = JsonParser(read_text_file_or_throw(candidate.string())).parse();
        if (!root.is_object()) {
            continue;
        }
        const JsonObject& obj = root.as_object();
        if (get_string(obj, "fit_scope") != "device_contention") {
            continue;
        }

        evidence.found_profile = true;
        auto samples_it = obj.find("observed_samples");
        if (samples_it == obj.end() || !samples_it->second.is_array()) {
            evidence.failure_detail =
                "Device contention calibration profile did not declare observed_samples.";
            continue;
        }

        for (const auto& sample_value : samples_it->second.as_array()) {
            if (!sample_value.is_object()) {
                continue;
            }
            const JsonObject& sample_obj = sample_value.as_object();
            const double occupancy_ratio = get_number(sample_obj, "occupancy_ratio", 0.0);
            const double contention_delay_us = get_number(sample_obj, "contention_delay_us", 0.0);
            if (occupancy_ratio > 0.0 && contention_delay_us > 0.0) {
                evidence.matching_sample_count += 1;
            }
        }
    }
    if (!evidence.found_profile && evidence.failure_detail.empty()) {
        evidence.failure_detail =
            "No device_contention calibration profile was found in the matched calibration inputs.";
    }
    return evidence;
}

MemoryHierarchyCalibrationEvidence inspect_memory_hierarchy_calibration_inputs(
    const std::string& package_path,
    const std::vector<std::string>& calibration_inputs) {
    MemoryHierarchyCalibrationEvidence evidence;
    for (const auto& input : calibration_inputs) {
        const std::filesystem::path candidate = resolve_calibration_input_path(package_path, input);
        if (!std::filesystem::exists(candidate)) {
            continue;
        }

        JsonValue root = JsonParser(read_text_file_or_throw(candidate.string())).parse();
        if (!root.is_object()) {
            continue;
        }
        const JsonObject& obj = root.as_object();
        if (get_string(obj, "fit_scope") != "memory_hierarchy") {
            continue;
        }

        evidence.found_profile = true;
        auto samples_it = obj.find("observed_samples");
        if (samples_it == obj.end() || !samples_it->second.is_array()) {
            evidence.failure_detail =
                "Memory hierarchy calibration profile did not declare observed_samples.";
            continue;
        }

        for (const auto& sample_value : samples_it->second.as_array()) {
            if (!sample_value.is_object()) {
                continue;
            }
            const JsonObject& sample_obj = sample_value.as_object();
            const double kv_pressure_ratio = get_number(sample_obj, "kv_pressure_ratio", 0.0);
            const double page_contention_ratio = get_number(sample_obj, "page_contention_ratio", 0.0);
            const double kv_page_count = get_number(sample_obj, "kv_page_count", 0.0);
            if (kv_pressure_ratio > 0.0 && page_contention_ratio > 0.0 && kv_page_count > 0.0) {
                evidence.matching_sample_count += 1;
            }
        }
    }
    if (!evidence.found_profile && evidence.failure_detail.empty()) {
        evidence.failure_detail =
            "No memory_hierarchy calibration profile was found in the matched calibration inputs.";
    }
    return evidence;
}

namespace {

bool is_production_trace_calibration_population(const JsonObject& obj) {
    const std::string calibration_population = get_string(obj, "calibration_population");
    const std::string trace_population = get_string(obj, "trace_population");
    return calibration_population == "production_trace_window" ||
           calibration_population == "production_trace_sample" ||
           trace_population == "production_trace_window" ||
           trace_population == "production_trace_sample";
}

const std::vector<std::string>& production_trace_calibration_scopes() {
    static const std::vector<std::string> scopes = {
        "memory_hierarchy",
        "device_contention",
        "fabric_feedback_policy"
    };
    return scopes;
}

void append_unique_string(std::vector<std::string>& values, const std::string& value) {
    if (value.empty()) {
        return;
    }
    if (std::find(values.begin(), values.end(), value) == values.end()) {
        values.push_back(value);
    }
}

} // namespace

std::vector<std::string> missing_production_trace_calibration_scopes(
    const std::vector<std::string>& matched_scopes) {
    std::vector<std::string> missing_scopes;
    for (const auto& scope : production_trace_calibration_scopes()) {
        if (std::find(matched_scopes.begin(), matched_scopes.end(), scope) == matched_scopes.end()) {
            missing_scopes.push_back(scope);
        }
    }
    return missing_scopes;
}

namespace {

void append_production_trace_window_match(ProductionTraceCalibrationCoverageEvidence& evidence,
                                          const std::string& scope) {
    append_unique_string(evidence.matched_scopes, scope);
    if (!scope.empty()) {
        evidence.matching_window_count_by_scope[scope] += 1;
    }
}

} // namespace

std::string production_trace_scope_counts_summary(
    const ProductionTraceCalibrationCoverageEvidence& evidence) {
    std::vector<std::string> entries;
    for (const auto& scope : production_trace_calibration_scopes()) {
        const auto it = evidence.matching_window_count_by_scope.find(scope);
        const uint64_t count = it == evidence.matching_window_count_by_scope.end() ? 0 : it->second;
        entries.push_back(scope + "=" + std::to_string(count));
    }
    return join_with_comma(entries);
}

std::vector<std::string> insufficient_production_trace_calibration_scopes(
    const ProductionTraceCalibrationCoverageEvidence& evidence,
    uint64_t required_windows_per_scope) {
    std::vector<std::string> insufficient_scopes;
    if (required_windows_per_scope == 0) {
        return insufficient_scopes;
    }
    for (const auto& scope : production_trace_calibration_scopes()) {
        const auto it = evidence.matching_window_count_by_scope.find(scope);
        const uint64_t count = it == evidence.matching_window_count_by_scope.end() ? 0 : it->second;
        if (count < required_windows_per_scope) {
            insufficient_scopes.push_back(scope);
        }
    }
    return insufficient_scopes;
}

ProductionTraceCalibrationCoverageEvidence inspect_production_trace_calibration_inputs(
    const std::string& package_path,
    const std::vector<std::string>& calibration_inputs) {
    ProductionTraceCalibrationCoverageEvidence evidence;
    for (const auto& input : calibration_inputs) {
        const std::filesystem::path candidate = resolve_calibration_input_path(package_path, input);
        if (!std::filesystem::exists(candidate)) {
            continue;
        }

        JsonValue root = JsonParser(read_text_file_or_throw(candidate.string())).parse();
        if (!root.is_object()) {
            continue;
        }
        const JsonObject& obj = root.as_object();
        if (!is_production_trace_calibration_population(obj)) {
            continue;
        }

        evidence.found_profile = true;
        const std::string fit_scope = get_string(obj, "fit_scope");
        auto windows_it = obj.find("observed_windows");
        if (windows_it != obj.end() && windows_it->second.is_array()) {
            for (const auto& window_value : windows_it->second.as_array()) {
                if (!window_value.is_object()) {
                    continue;
                }
                const JsonObject& window_obj = window_value.as_object();
                const std::string source_mode = get_string(window_obj, "source_mode", get_string(obj, "source_mode"));
                if (source_mode.empty() || source_mode == "real_trace") {
                    evidence.matching_window_count += 1;
                    append_production_trace_window_match(
                        evidence,
                        get_string(window_obj, "fit_scope", fit_scope));
                }
            }
        }

        auto samples_it = obj.find("observed_samples");
        if (samples_it != obj.end() && samples_it->second.is_array()) {
            for (const auto& sample_value : samples_it->second.as_array()) {
                if (!sample_value.is_object()) {
                    continue;
                }
                const JsonObject& sample_obj = sample_value.as_object();
                const std::string source_mode = get_string(sample_obj, "source_mode", get_string(obj, "source_mode"));
                if (source_mode.empty() || source_mode == "real_trace") {
                    evidence.matching_window_count += 1;
                    append_production_trace_window_match(
                        evidence,
                        get_string(sample_obj, "fit_scope", fit_scope));
                }
            }
        }

        if (windows_it == obj.end() && samples_it == obj.end()) {
            evidence.failure_detail =
                "Production-trace calibration profile did not declare observed_windows or observed_samples.";
        }
    }
    if (!evidence.found_profile && evidence.failure_detail.empty()) {
        evidence.failure_detail =
            "No production-trace calibration profile was found in the matched calibration inputs.";
    }
    return evidence;
}

} // namespace TileSim::Core::layer_calibration
