#ifndef TILESIM_S8_VALIDATION_INDEPENDENT_VALIDATION_H
#define TILESIM_S8_VALIDATION_INDEPENDENT_VALIDATION_H

#include "Core/LayerAdapters.h"
#include "S8_Validation/CalibrationEvidence.h"

#include <cstdint>
#include <limits>
#include <map>
#include <string>
#include <vector>

namespace TileSim {
namespace S8 {

inline constexpr const char *kIndependentValidationManifestSchemaVersion =
    "tilesim.independent_validation.manifest.v1";
inline constexpr const char *kIndependentValidationReportSchemaVersion =
    "tilesim.independent_validation.report.v1";
inline constexpr const char *kIndependentValidationSampleMatchRule =
    "scenario_id/request_id|observation_id+hardware_scope+metric_kind+unit+lane+profile_id+"
    "operating_region";

// IV-1 deliberately wraps, rather than changes, RunManifest and
// CalibrationAssetRecord.  The wrapper is frozen before a comparison starts.
struct IndependentValidationManifest {
    std::string schema_version = kIndependentValidationManifestSchemaVersion;
    std::string validation_id;
    RunManifest run_manifest;
    std::string hardware_scope;
    std::string topology_summary;
    std::string trace_summary;
    std::string parameter_summary;
    std::string configuration_summary;
    std::string device_profile_id;
    std::string device_profile_sha256;
    std::string network_profile_id;
    std::string network_profile_sha256;
    std::vector<std::string> calibration_asset_ids;
    std::vector<std::string> calibration_asset_sha256;
    std::vector<std::string> held_out_asset_ids;
    std::vector<std::string> held_out_asset_sha256;
    std::map<std::string, std::string> timing_boundaries;
    std::string time_unit = "ps";
    std::string byte_unit = "bytes";
    std::string scenario_id;
    std::string sample_match_rule = kIndependentValidationSampleMatchRule;
    std::vector<std::string> metric_definitions;
    std::map<std::string, double> error_budgets;
    std::map<std::string, std::string> budget_layers;
    std::map<std::string, std::uint64_t> minimum_sample_counts;
    std::map<std::string, std::uint64_t> required_percentiles;
    std::uint64_t deterministic_seed = 0;
    std::string deterministic_parameters;
    std::string generation_command;
    std::string tool_version;
    std::string requested_claim_scope;
    bool frozen = true;
};

struct IndependentValidationSampleKey {
    std::string scenario_id;
    std::string subject_id;
    std::string hardware_scope;
    std::string metric_kind;
    std::string unit;
    std::string lane; // calibration or held_out
    std::string profile_id;
    std::map<std::string, std::string> operating_region;
    // Nonzero for percentile statistics (for example 50, 95, or 99).  A
    // zero value denotes a scalar/request metric rather than a percentile.
    std::uint64_t percentile = 0;
};

struct IndependentValidationObservation {
    IndependentValidationSampleKey key;
    // Authenticated calibration assets carry the model/input coordinate.  A
    // finite value is required when a real observation is checked against its
    // content file; synthetic fixtures may leave it unset.
    double input = std::numeric_limits<double>::quiet_NaN();
    double value = 0.0;
    std::string asset_id;
    std::string observation_id;
    std::string source_object_id;
};

struct IndependentValidationSimulation {
    IndependentValidationSampleKey key;
    double value = 0.0;
    std::string observation_id;
    std::string source_object_id;
};

struct IndependentValidationMetricResult {
    std::string metric_kind;
    std::string layer;
    std::string unit;
    std::string lane;
    std::string hardware_scope;
    std::string profile_id;
    std::map<std::string, std::string> operating_region;
    std::uint64_t percentile = 0;
    std::uint64_t sample_count = 0;
    double coverage = 0.0;
    double absolute_error = 0.0;
    double relative_error = 0.0;
    double mean_absolute_error = 0.0;
    double p95_relative_error = 0.0;
    double maximum_relative_error = 0.0;
    double error_budget = 0.0;
    std::string denominator_policy = "absolute_error_when_observed_near_zero";
    bool passed = false;
    std::vector<std::string> failed_sample_ids;
};

struct IndependentValidationReport {
    std::string schema_version = kIndependentValidationReportSchemaVersion;
    std::string report_id;
    std::string validation_id;
    std::string validation_manifest_identity;
    std::string sample_set_identity;
    std::string run_id;
    std::string run_manifest_identity;
    std::string calibration_workflow_identity;
    std::vector<std::string> calibration_asset_ids;
    std::vector<std::string> calibration_asset_sha256;
    std::vector<std::string> held_out_asset_ids;
    std::vector<std::string> held_out_asset_sha256;
    std::string metrics_artifact_identity;
    std::string validation_artifact_identity;
    std::string execution_envelope_identity;
    std::string profile_identity;
    Core::TraceProvenance provenance;
    std::string effective_claim_scope = kClaimAwaitingCalibration;
    std::vector<std::string> downgrade_reasons;
    std::vector<IndependentValidationMetricResult> metrics;
    std::vector<std::string> errors;
    bool passed = false;
};

struct IndependentValidationRequest {
    IndependentValidationManifest manifest;
    CalibrationEvidenceBundle evidence;
    const Core::MetricsReport *metrics_report = nullptr;
    const Core::ValidationReport *validation_report = nullptr;
    const Core::TailCauseChainReport *tail_report = nullptr;
    const Core::S7ExecutionEnvelope *execution_envelope = nullptr;
    std::vector<IndependentValidationObservation> observed_samples;
    std::vector<IndependentValidationSimulation> simulated_samples;
    // These flags are supplied by the fitting/selection stage.  IV-1 rejects
    // the run if a held-out result was allowed to influence that stage.
    bool held_out_used_for_fitting = false;
    bool held_out_changed_model_selection = false;
};

struct IndependentValidationResult {
    Core::ContractResult result;
    IndependentValidationReport report;
};

Core::ContractResult
validate_independent_validation_manifest(const IndependentValidationManifest &manifest);

IndependentValidationResult run_independent_validation(const IndependentValidationRequest &request);

std::string independent_validation_sample_identity(const IndependentValidationSampleKey &key);
std::string independent_validation_manifest_identity(const IndependentValidationManifest &manifest);
std::string independent_validation_report_identity(const IndependentValidationReport &report);
std::string to_json(const IndependentValidationManifest &manifest);
std::string to_json(const IndependentValidationMetricResult &metric);
std::string to_json(const IndependentValidationReport &report);

} // namespace S8
} // namespace TileSim

#endif // TILESIM_S8_VALIDATION_INDEPENDENT_VALIDATION_H
