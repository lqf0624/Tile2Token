#pragma once

#include "Core/LayerAdapters.h"

#include <unordered_map>

namespace TileSim::Core::layer_calibration {

struct ValidationBaselineManifest {
    std::string manifest_id;
    std::string validation_scope;
    std::string trace_name;
    std::string trace_kind;
    TraceSourceMode source_mode = TraceSourceMode::Unknown;
    CalibrationLevel calibration_level = CalibrationLevel::Unknown;
    AllowedClaimScope allowed_claim_scope = AllowedClaimScope::Unknown;
    double expected_end_to_end_latency_us = 0.0;
    double latency_tolerance_us = 0.0;
    uint64_t expected_runtime_event_count = 0;
    uint64_t expected_fabric_record_count = 0;
    uint64_t expected_device_task_count = 0;
    double expected_device_contention_delay_us = 0.0;
    double device_contention_tolerance_us = 0.0;
    double expected_max_device_occupancy_ratio = 0.0;
    double device_occupancy_tolerance = 0.0;
    uint64_t expected_device_contention_calibration_min_samples = 0;
    uint64_t expected_memory_event_count = 0;
    uint64_t expected_kv_eviction_event_count = 0;
    uint64_t expected_evicted_request_count = 0;
    uint64_t expected_page_contention_event_count = 0;
    uint64_t expected_total_kv_pages = 0;
    double expected_max_kv_pressure_ratio = 0.0;
    double memory_pressure_tolerance = 0.0;
    double expected_max_page_contention_ratio = 0.0;
    double page_contention_tolerance = 0.0;
    uint64_t expected_memory_hierarchy_calibration_min_samples = 0;
    uint64_t expected_fabric_backpressure_event_count = 0;
    std::string expected_fabric_feedback_scheduler;
    std::string expected_fabric_feedback_action;
    uint64_t expected_fabric_feedback_prefill_batch_limit = 0;
    uint64_t expected_fabric_feedback_application_min_s2_nodes = 0;
    uint64_t expected_fabric_feedback_calibration_min_windows = 0;
    uint64_t expected_production_trace_calibration_min_windows = 0;
    uint64_t expected_production_trace_calibration_min_windows_per_scope = 0;
    std::vector<std::string> required_calibration_inputs;
};

struct FabricFeedbackCalibrationEvidence {
    bool found_profile = false;
    uint64_t matching_window_count = 0;
    std::string failure_detail;
};

struct DeviceContentionCalibrationEvidence {
    bool found_profile = false;
    uint64_t matching_sample_count = 0;
    std::string failure_detail;
};

struct MemoryHierarchyCalibrationEvidence {
    bool found_profile = false;
    uint64_t matching_sample_count = 0;
    std::string failure_detail;
};

struct ProductionTraceCalibrationCoverageEvidence {
    bool found_profile = false;
    uint64_t matching_window_count = 0;
    std::vector<std::string> matched_scopes;
    std::unordered_map<std::string, uint64_t> matching_window_count_by_scope;
    std::string failure_detail;
};

struct ValidationBaselinePackage {
    std::string package_id;
    std::vector<ValidationBaselineManifest> manifests;
};

struct ValidationBaselineLookupResult {
    bool package_loaded = false;
    bool manifest_matched = false;
    std::string package_path;
    std::string failure_detail;
    ValidationBaselinePackage package;
    ValidationBaselineManifest manifest;
};

std::string resolve_validation_lane(const TraceProvenance& provenance);

bool is_held_out_validation_lane(const TraceProvenance& provenance);

ValidationBaselineLookupResult find_matching_validation_baseline(const ValidationReport& report);

std::string join_with_comma(const std::vector<std::string>& values);

bool calibration_inputs_exist(const std::string& package_path,
                              const std::vector<std::string>& calibration_inputs,
                              std::vector<std::string>* missing_inputs);

FabricFeedbackCalibrationEvidence inspect_fabric_feedback_calibration_inputs(
    const std::string& package_path,
    const std::vector<std::string>& calibration_inputs,
    const std::string& expected_scheduler,
    const std::string& expected_action);

DeviceContentionCalibrationEvidence inspect_device_contention_calibration_inputs(
    const std::string& package_path,
    const std::vector<std::string>& calibration_inputs);

MemoryHierarchyCalibrationEvidence inspect_memory_hierarchy_calibration_inputs(
    const std::string& package_path,
    const std::vector<std::string>& calibration_inputs);

std::vector<std::string> missing_production_trace_calibration_scopes(
    const std::vector<std::string>& matched_scopes);

std::string production_trace_scope_counts_summary(
    const ProductionTraceCalibrationCoverageEvidence& evidence);

std::vector<std::string> insufficient_production_trace_calibration_scopes(
    const ProductionTraceCalibrationCoverageEvidence& evidence,
    uint64_t required_windows_per_scope);

ProductionTraceCalibrationCoverageEvidence inspect_production_trace_calibration_inputs(
    const std::string& package_path,
    const std::vector<std::string>& calibration_inputs);

} // namespace TileSim::Core::layer_calibration
