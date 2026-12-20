#ifndef TILESIM_S8_VALIDATION_CALIBRATION_EVIDENCE_H
#define TILESIM_S8_VALIDATION_CALIBRATION_EVIDENCE_H

#include "Core/PlatformContracts.h"
#include "S8_Validation/CalibrationWorkflow.h"

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace TileSim {
namespace Core {
struct MetricsReport;
struct TailCauseChainReport;
struct S7ExecutionEnvelope;
struct ValidationReport;
} // namespace Core

namespace S8 {

inline constexpr const char *kCalibrationEvidenceSchemaVersion = "tilesim.calibration.evidence.v1";
inline constexpr const char *kRunManifestSchemaVersion = "tilesim.run_manifest.v1";
inline constexpr const char *kCalibrationAssetRecordSchemaVersion =
    "tilesim.calibration.asset_record.v1";

// CA-1 keeps the requested claim separate from the claim that the available
// evidence can actually support.  These strings are intentionally more
// expressive than Core::AllowedClaimScope because synthetic and compatibility
// checks are evidence grades, not real-system claims.
inline constexpr const char *kClaimSyntheticConsistency = "synthetic_consistency";
inline constexpr const char *kClaimCompatibilityCrossCheck = "compatibility_cross_check";
inline constexpr const char *kClaimAwaitingCalibration = "awaiting_calibration";
inline constexpr const char *kClaimExploratory = "exploratory";
inline constexpr const char *kClaimComparative = "comparative";
inline constexpr const char *kClaimCalibratedPrediction = "calibrated_prediction";
inline constexpr const char *kClaimHeldOutValidation = "held_out_validation";

struct RunManifest {
    std::string schema_version = kRunManifestSchemaVersion;
    std::string run_id;
    std::string git_commit;
    std::string engine_type;
    std::string engine_semantic_version;
    std::string model_id;
    std::string model_version;
    std::string package_id;
    std::string experiment_id;
    std::string physical_run_id;
    std::string trace_sha256;
    std::string topology_sha256;
    std::string parameter_sha256;
    std::string configuration_sha256;
    std::string gpu_model;
    std::string driver_version;
    std::string cuda_version;
    std::string communication_library;
    std::string topology;
    Core::GpuParticipationMode gpu_participation_mode = Core::GpuParticipationMode::GpuFree;
    Core::FidelityTier fidelity_tier = Core::FidelityTier::Analytical;
    std::string fidelity_policy;
    std::map<std::string, std::string> timing_boundaries;
    uint64_t warmup_count = 0;
    std::string synchronization;
    std::string capture_window;
    uint64_t event_loss_count = 0;
    double instrumentation_overhead = 0.0;
    std::string started_at;
    std::string finished_at;
    Core::TraceProvenance provenance;
    std::string requested_claim_scope;
    std::vector<std::string> participating_run_ids;
};

struct CalibrationAssetRecord {
    std::string schema_version = kCalibrationAssetRecordSchemaVersion;
    std::string asset_id;
    std::string content_path;
    std::string sha256;
    Core::TraceSourceMode source_mode = Core::TraceSourceMode::Unknown;
    std::string source_id;
    std::string subsystem;
    std::string fit_scope;
    std::string generation_or_collection_method;
    std::string tool_version;
    std::string hardware_environment;
    std::string software_environment;
    std::string model_id;
    std::string model_version;
    std::string engine;
    std::string topology;
    std::string input_unit;
    std::string observed_unit;
    std::map<std::string, std::string> valid_regime;
    uint64_t warmup_count = 0;
    std::string synchronization;
    std::string capture_window;
    uint64_t event_loss_count = 0;
    double instrumentation_overhead = 0.0;
    std::set<std::string> observed_fields;
    std::set<std::string> inferred_fields;
    std::string intended_use;
    CalibrationAssetPurpose purpose = CalibrationAssetPurpose::Calibration;
    std::string allowed_claim_scope;
    std::string license_spdx;
    bool authenticated_collection = false;
    std::string collector_attestation;
};

struct EvidenceArtifactIdentity {
    std::string artifact_id;
    std::string artifact_kind;
    std::string schema_revision;
    // Digest of the serialized artifact payload.  Available artifacts must
    // carry a verified digest so report identity changes with report content.
    std::string content_sha256;
    std::string run_id;
    std::string package_id;
    std::string experiment_id;
    std::string physical_run_id;
    Core::TraceProvenance provenance;
    std::string claim_scope;
    bool available = true;
};

struct EvidenceObjectCatalog {
    std::set<std::string> metric_ids;
    std::set<std::string> request_ids;
    std::set<std::string> phase_ids;
    std::set<std::string> model_execution_call_ids;
    std::set<std::string> execution_fragment_ids;
    std::set<std::string> resource_operation_ids;
    std::set<std::string> model_parameter_ids;
    std::set<std::string> validation_check_ids;
    // Resource operation identity includes the declared resource domain; a
    // link must not relabel a device operation as network evidence.
    std::map<std::string, std::string> resource_operation_kinds;
    // Undirected relationships derived from run-bound subject references and
    // resource-operation edges.  Each node uses a length-prefixed kind/id key.
    std::set<std::pair<std::string, std::string>> relationship_edges;
    // Conflicting resource domains for one run-bound operation ID are
    // retained so validation can fail closed instead of keeping the first.
    std::set<std::string> conflicting_resource_operation_ids;
    // Duplicate operation IDs with different fragment/request identity are
    // retained so validation cannot merge ambiguous execution records.
    std::set<std::string> conflicting_operation_identity_ids;
    // Subject references are checked against the run-bound report objects
    // before a catalog is accepted.
    std::set<std::string> unresolved_subject_references;
    std::set<std::string> conflicting_subject_phase_references;
    std::set<std::string> duplicate_request_ids;
    std::set<std::string> duplicate_validation_check_ids;
};

struct EvidenceChainLink {
    std::string link_id;
    std::string metric_id;
    std::string request_id;
    std::string phase_id;
    std::string model_execution_call_id;
    std::string execution_fragment_id;
    std::string resource_operation_id;
    std::string resource_kind;
    std::string model_parameter_id;
    std::string calibration_asset_id;
    std::string validation_check_id;
    std::string computation;
    // When an authenticated observation file contains more than one sample
    // for the same request/metric, the observation identity disambiguates the
    // exact evidence edge.  The field remains optional for legacy CA-1 links;
    // IV-1 fails closed unless a legacy link is unambiguous.
    std::string observation_id;
};

struct CalibrationEvidenceBundle {
    std::string schema_version = kCalibrationEvidenceSchemaVersion;
    RunManifest run_manifest;
    std::vector<CalibrationAssetRecord> assets;
    std::vector<EvidenceArtifactIdentity> artifacts;
    EvidenceObjectCatalog objects;
    // Serialized provenance for the catalog.  This flag is not trusted as an
    // authorization signal; only the run-bound validation overload can mark a
    // catalog usable for resolving evidence links.
    bool object_catalog_verified = false;
    std::vector<EvidenceChainLink> evidence_links;
    bool independent_held_out_validation = false;
    bool calibration_workflow_passed = false;
};

struct ClaimScopeDecision {
    std::string requested_scope;
    std::string effective_scope = kClaimAwaitingCalibration;
    bool downgraded = true;
    std::vector<std::string> reasons;
};

struct CalibrationEvidenceValidationResult {
    Core::ContractResult result;
    std::string run_identity;
    std::string report_identity;
    ClaimScopeDecision claim_scope;
};

Core::ContractResult validate_run_manifest(const RunManifest &manifest);
Core::ContractResult
validate_calibration_asset_records(const std::vector<CalibrationAssetRecord> &assets,
                                   bool verify_files = false);
EvidenceObjectCatalog build_evidence_object_catalog(const Core::MetricsReport &metrics,
                                                    const Core::TailCauseChainReport *tail,
                                                    const Core::S7ExecutionEnvelope &envelope,
                                                    const Core::ValidationReport &validation);
Core::ContractResult validate_evidence_object_catalog(const EvidenceObjectCatalog &objects,
                                                      const Core::MetricsReport &metrics,
                                                      const Core::TailCauseChainReport *tail,
                                                      const Core::S7ExecutionEnvelope &envelope,
                                                      const Core::ValidationReport &validation);
ClaimScopeDecision resolve_claim_scope(const RunManifest &manifest,
                                       const std::vector<CalibrationAssetRecord> &assets,
                                       bool calibration_workflow_passed,
                                       bool independent_held_out_validation);
CalibrationEvidenceValidationResult
validate_calibration_evidence(const CalibrationEvidenceBundle &bundle);
CalibrationEvidenceValidationResult validate_calibration_evidence(
    const CalibrationEvidenceBundle &bundle, const Core::MetricsReport &metrics,
    const Core::TailCauseChainReport *tail, const Core::S7ExecutionEnvelope &envelope,
    const Core::ValidationReport &validation);

// These adapters let CA-1 validate the existing S7/S8/S9 report surfaces
// without replacing their schemas or making the object loader reopen files.
Core::ContractResult validate_run_bound_artifacts(const RunManifest &manifest,
                                                  const Core::MetricsReport &metrics,
                                                  const Core::TailCauseChainReport *tail,
                                                  const Core::S7ExecutionEnvelope &envelope,
                                                  const Core::ValidationReport &validation);

std::string canonical_run_manifest(const RunManifest &manifest);
std::string run_manifest_identity(const RunManifest &manifest);
std::string evidence_report_identity(const CalibrationEvidenceBundle &bundle,
                                     const ClaimScopeDecision &claim_scope);
std::string to_json(const RunManifest &manifest);
std::string to_json(const CalibrationAssetRecord &asset);
std::string to_json(const CalibrationEvidenceBundle &bundle);
std::string to_json(const CalibrationEvidenceValidationResult &result);

} // namespace S8
} // namespace TileSim

#endif // TILESIM_S8_VALIDATION_CALIBRATION_EVIDENCE_H
