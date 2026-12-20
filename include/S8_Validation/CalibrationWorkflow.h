#ifndef TILESIM_S8_VALIDATION_CALIBRATION_WORKFLOW_H
#define TILESIM_S8_VALIDATION_CALIBRATION_WORKFLOW_H

#include "Core/PlatformContracts.h"

#include <map>
#include <string>
#include <vector>

namespace TileSim {
namespace S8 {

inline constexpr const char *kCalibrationAssetManifestSchemaVersion =
    "tilesim.calibration.asset_manifest.v1alpha1";
inline constexpr const char *kCalibrationObservationSchemaVersion =
    "tilesim.calibration.observations.v1alpha1";
inline constexpr const char *kCalibrationWorkflowReportSchemaVersion =
    "tilesim.calibration.workflow_report.v1alpha1";

enum class CalibrationAssetPurpose { Calibration, HeldOutValidation };
enum class CalibrationAssetKind { OfflineFixture, RealMeasurement };

struct CalibrationObservation {
    std::string observation_id;
    double input = 0.0;
    double observed = 0.0;
};

struct CalibrationAsset {
    std::string asset_id;
    std::string subsystem;
    std::string fit_scope;
    CalibrationAssetPurpose purpose = CalibrationAssetPurpose::Calibration;
    CalibrationAssetKind kind = CalibrationAssetKind::OfflineFixture;
    Core::TraceSourceMode source_mode = Core::TraceSourceMode::Unknown;
    std::string version;
    std::string content_path;
    std::string raw_run_group; // Collection-run identity, independent of asset/file/observation IDs.
    std::string raw_run_source_path, raw_run_source_sha256; // Pinned original record containing physical_run_id.
    std::string sha256;
    std::string input_unit;
    std::string observed_unit;
    std::map<std::string, std::string> operating_region;
    std::string license_spdx;
    std::string collection_adapter;
    double relative_error_budget = 0.0;
    std::vector<CalibrationObservation> observations;
};

struct CalibrationAssetManifest {
    std::string schema_version = kCalibrationAssetManifestSchemaVersion;
    std::string manifest_id;
    std::string manifest_path;
    std::vector<CalibrationAsset> assets;
};

struct CalibrationAssetLoadResult {
    Core::ContractResult result;
    CalibrationAssetManifest manifest;
};

struct CalibrationModelFit {
    std::string model_kind;
    double slope = 0.0;
    double intercept = 0.0;
    double selection_mae = 0.0;
};

struct CalibrationScopeReport {
    std::string subsystem;
    std::string fit_scope;
    std::string input_unit;
    std::string observed_unit;
    std::map<std::string, std::string> operating_region;
    uint64_t calibration_sample_count = 0;
    uint64_t held_out_sample_count = 0;
    std::vector<std::string> calibration_run_groups, held_out_run_groups;
    CalibrationModelFit selected_model;
    double held_out_mae = 0.0;
    double held_out_p95_relative_error = 0.0;
    double held_out_max_relative_error = 0.0;
    double relative_error_budget = 0.0;
    bool error_budget_passed = false;
    std::vector<std::string> calibration_asset_ids;
    std::vector<std::string> calibration_asset_sha256;
    std::vector<std::string> held_out_asset_ids;
    std::vector<std::string> held_out_asset_sha256;
};

struct CalibrationWorkflowReport {
    std::string schema_version = kCalibrationWorkflowReportSchemaVersion;
    std::string report_id;
    std::string manifest_id;
    std::string status;
    std::string evidence_tier;
    std::string allowed_claim_scope;
    std::vector<CalibrationScopeReport> scopes;
    std::vector<Core::ContractError> errors;
};

std::string to_string(CalibrationAssetPurpose purpose);
std::string to_string(CalibrationAssetKind kind);

std::string sha256_file(const std::string &path);
std::string sha256_content(const std::string &content);
CalibrationAssetLoadResult load_calibration_asset_manifest(const std::string &path) noexcept;
CalibrationWorkflowReport run_calibration_workflow(const CalibrationAssetManifest &manifest);
std::string to_json(const CalibrationAssetManifest &manifest);
std::string to_json(const CalibrationWorkflowReport &report);

} // namespace S8
} // namespace TileSim

#endif // TILESIM_S8_VALIDATION_CALIBRATION_WORKFLOW_H
