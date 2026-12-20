#include "WindTunnelInternal.h"
#include "Core/CandidateExploration.h"
#include "Core/JsonValue.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cmath>
#include <functional>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>

namespace TileSim::Core {

using wind_tunnel::ExecutionObservationAudit;
using wind_tunnel::HeldOutGateAudit;
using wind_tunnel::audit_execution_observation;
using wind_tunnel::audit_held_out_gate;
using wind_tunnel::execution_observation_matches_artifacts;
using wind_tunnel::kMaxDesignSpaceManifestTransfers;

ContractResult
validate_f7_contract_set(const DesignSpaceReport &design_space, const MetricsReport &metrics,
                         const S7ExecutionEnvelope &envelope, const ValidationReport &validation,
                         const WindTunnelRunSummary &summary, const Fabric::TopologySpec &topology,
                         const SubsystemExecutionResult &execution_result) {
    const auto fail = [](const std::string &code, const std::string &message,
                         const std::string &path) {
        return contract_fail_closed(ErrorCategory::ContractViolation, code, message, path);
    };
    if (design_space.schema_version != kDesignSpaceReportSchemaVersion) {
        return fail("F7_UNSUPPORTED_DESIGN_SPACE_SCHEMA", "unsupported design-space schema",
                    "/design_space/schema_version");
    }
    if (metrics.schema_version != kMetricsReportSchemaVersion) {
        return fail("F7_UNSUPPORTED_METRICS_SCHEMA", "unsupported metrics schema",
                    "/metrics/schema_version");
    }
    if (validation.schema_version != kValidationReportSchemaVersion) {
        return fail("F7_UNSUPPORTED_VALIDATION_SCHEMA", "unsupported validation schema",
                    "/validation/schema_version");
    }
    if (envelope.schema_version != kS7ExecutionEnvelopeSchemaVersion) {
        return fail("F7_UNSUPPORTED_ENVELOPE_SCHEMA", "unsupported execution-envelope schema",
                    "/execution_envelope/schema_version");
    }
    if (design_space.run_id.empty() || design_space.run_id != metrics.run_id ||
        design_space.run_id != envelope.run_id || design_space.run_id != validation.run_id ||
        design_space.run_id != summary.run_id) {
        return fail("F7_RUN_BINDING_MISMATCH",
                    "design-space, metrics, execution-envelope, validation, and "
                    "execution-summary artifacts must bind the same run_id",
                    "/run_id");
    }
    const ExecutionObservationAudit execution = audit_execution_observation(execution_result);
    if (!execution_observation_matches_artifacts(execution, envelope, summary)) {
        return fail("F7_EXECUTION_OBSERVATION_MISMATCH",
                    "summary and execution-envelope measurements must be nonnegative and match "
                    "the runtime trace and Fabric timeline",
                    "/execution_envelope");
    }
    if (design_space.execution_scope != "S6_only") {
        return fail("F7_EXECUTION_SCOPE_UNSUPPORTED",
                    "the current design-space contract is restricted to S6_only",
                    "/design_space/execution_scope");
    }
    // Only design exploration admits an absent provenance tuple. All actual
    // inputs use the same evidence rules as the metrics and replay contracts.
    TraceProvenance candidate;
    candidate.source_mode = trace_source_mode_from_string(design_space.candidate_source_mode);
    candidate.calibration_level =
        calibration_level_from_string(design_space.candidate_calibration_level);
    candidate.allowed_claim_scope =
        allowed_claim_scope_from_string(design_space.candidate_allowed_claim_scope);
    if (candidate.source_mode == TraceSourceMode::Unknown &&
        design_space.candidate_source_mode != "not_applicable") {
        return fail("F7_PROVENANCE_UNSUPPORTED", "design-space provenance is unsupported",
                    "/design_space/provenance/source_mode");
    }
    const bool absent_provenance =
        design_space.candidate_source_mode == "not_applicable" &&
        design_space.candidate_calibration_level == "not_applicable" &&
        design_space.candidate_allowed_claim_scope == "not_applicable";
    if (!absent_provenance && !wind_tunnel::supported_trace_provenance(candidate)) {
        return fail("F7_PROVENANCE_UPGRADE_REJECTED",
                    "candidate source mode, calibration level, and claim scope must form a "
                    "supported provenance tuple",
                    "/design_space/provenance");
    }
    const bool synthetic_provenance = candidate.source_mode == TraceSourceMode::SyntheticTrace;
    const bool compatibility_provenance =
        candidate.source_mode == TraceSourceMode::CompatibilityHarnessTrace;
    const bool real_provenance = candidate.source_mode == TraceSourceMode::RealTrace;
    const bool synthetic_lane = synthetic_provenance &&
                                design_space.validation_lane == "synthetic_consistency" &&
                                design_space.evidence_tier == "synthetic_consistency";
    const bool compatibility_lane =
        compatibility_provenance &&
        design_space.validation_lane == "compatibility_cross_check" &&
        design_space.evidence_tier == "compatibility_semantic_cross_check";
    const bool held_out_real_lane =
        real_provenance && design_space.candidate_calibration_level == "held_out_validated" &&
        design_space.validation_lane == "held_out_real_trace" &&
        design_space.evidence_tier == "held_out_validation";
    const bool calibration_real_lane =
        real_provenance && design_space.candidate_calibration_level != "held_out_validated" &&
        design_space.validation_lane == "real_trace_calibration" &&
        design_space.evidence_tier == "real_trace_calibration";
    const bool absent_lane = absent_provenance && design_space.validation_lane == "not_executed" &&
                             design_space.evidence_tier == "not_applicable";
    if (!synthetic_lane && !compatibility_lane && !held_out_real_lane &&
        !calibration_real_lane && !absent_lane) {
        return fail("F7_PROVENANCE_UPGRADE_REJECTED",
                    "candidate validation lane and evidence tier must remain bounded by source "
                    "provenance",
                    "/design_space/evidence_tier");
    }
    const std::string synthetic_claim =
        "S6-only synthetic design-space comparison executes Fabric bandwidth, latency, "
        "oversubscription, workload size, and release timing; S1/S3/S4/S5 knobs are unresolved "
        "and are not claimed as executed.";
    const std::string synthetic_real_context_claim =
        "S6-only candidate runs remain synthetic-consistency evidence. The linked base run has "
        "real-trace validation context, but that evidence is not inherited by candidate rankings "
        "until per-candidate held-out gates are implemented.";
    const std::string synthetic_real_context_passed_claim =
        synthetic_real_context_claim +
        " The base-run held-out gate passed only for its original inputs.";
    const std::string compatibility_claim =
        "S6-only compatibility-harness design-space comparison supports semantic cross-checking "
        "only; it is not hardware-equivalence, calibrated-prediction, or held-out validation "
        "evidence.";
    const std::string calibration_real_claim =
        "S6-only real-trace design-space comparison supports calibration context within the "
        "candidate provenance; it is not held-out validation evidence.";
    const std::string held_out_real_claim =
        "S6-only candidate runs are bound to held-out real-trace provenance and may support "
        "held_out_validation only within this candidate execution scope.";
    const HeldOutGateAudit held_out_gate =
        audit_held_out_gate(metrics, execution, envelope, validation, summary);
    const bool claim_scope_matches =
        (synthetic_lane &&
         (design_space.claim_scope_summary == synthetic_claim ||
          (design_space.claim_scope_summary == synthetic_real_context_claim &&
           held_out_gate.has_held_out_real_context) ||
          (design_space.claim_scope_summary == synthetic_real_context_passed_claim &&
           held_out_gate.passed))) ||
        (compatibility_lane && design_space.claim_scope_summary == compatibility_claim) ||
        (calibration_real_lane && design_space.claim_scope_summary == calibration_real_claim) ||
        (held_out_real_lane && design_space.claim_scope_summary == held_out_real_claim) ||
        (absent_lane && design_space.claim_scope_summary ==
                            "No design-space candidate claim was requested or produced.");
    if (!claim_scope_matches) {
        return fail("F7_CLAIM_SCOPE_MISMATCH",
                    "design-space claim text must be the bounded canonical statement for its "
                    "candidate provenance and validation lane",
                    "/design_space/claim_scope_summary");
    }
    if (absent_lane) {
        if (design_space.candidate_count != 0 || design_space.promoted_candidate_count != 0 ||
            !design_space.ranking.empty() ||
            !design_space.analytical_vs_des_disagreements.empty() ||
            design_space.candidate_source != "not_executed" ||
            !design_space.pareto_front_id.empty() || !design_space.objective_set_id.empty() ||
            design_space.claim_scope_summary !=
                "No design-space candidate claim was requested or produced.") {
            return fail("F7_NOT_EXECUTED_RESULTS_PRESENT",
                        "the not-executed provenance tuple must not carry candidate results or "
                        "design-space claims",
                        "/design_space/candidates");
        }
        return contract_success();
    }
    if (design_space.candidate_count == 0 || design_space.ranking.empty()) {
        return fail("F7_ACTIVE_LANE_CANDIDATES_REQUIRED",
                    "every executed design-space lane must contain at least one candidate run",
                    "/design_space/candidates");
    }
    if (design_space.pareto_front_id.empty() || design_space.objective_set_id.empty()) {
        return fail("F7_PARETO_IDENTITY_MISSING",
                    "Pareto front and objective set require stable identities",
                    "/design_space/pareto_front_id");
    }
    std::map<std::string, size_t> topology_domains;
    for (size_t index = 0; index < topology.domains.size(); ++index) {
        const std::string &domain_id = topology.domains[index].domain_id;
        if (domain_id.empty() || !topology_domains.emplace(domain_id, index).second) {
            return fail("F7_DUPLICATE_TOPOLOGY_DOMAIN_ID",
                        "topology domain IDs must be nonempty and unique",
                        "/input_topology/topology/domains/" + std::to_string(index) +
                            "/domain_id");
        }
    }
    std::set<std::string> metrics_domains;
    for (size_t index = 0; index < metrics.system_metrics.fabric_domain_utilization.size();
         ++index) {
        const auto &domain = metrics.system_metrics.fabric_domain_utilization[index];
        const auto topology_domain = topology_domains.find(domain.domain_id);
        if (domain.domain_id.empty() || !metrics_domains.insert(domain.domain_id).second) {
            return fail("F7_DUPLICATE_METRICS_DOMAIN_ID",
                        "metrics domain IDs must be nonempty and unique",
                        "/metrics/system_summary/fabric_domain_utilization/" +
                            std::to_string(index) + "/domain_id");
        }
        if (topology_domain == topology_domains.end()) {
            return fail("F7_DANGLING_TOPOLOGY_DOMAIN_REF",
                        "metrics Fabric domain does not resolve in the bound topology",
                        "/metrics/system_summary/fabric_domain_utilization/" +
                            std::to_string(index) + "/topology_domain_ref");
        }
        const auto &ref = domain.topology_domain_ref;
        const std::string expected_pointer =
            "/topology/domains/" + std::to_string(topology_domain->second);
        if (domain.subject_refs.size() != 1 ||
            domain.subject_refs.front().kind != "fabric_domain" ||
            domain.subject_refs.front().id != domain.domain_id ||
            domain.subject_refs.front().fabric_domain_id != domain.domain_id) {
            return fail("F7_METRICS_DOMAIN_SUBJECT_MISMATCH",
                        "metrics Fabric-domain subject must match the stable domain identity",
                        "/metrics/system_summary/fabric_domain_utilization/" +
                            std::to_string(index) + "/subject_refs");
        }
        if (ref.run_id != metrics.run_id || ref.artifact_id != "input-topology" ||
            ref.schema_identity != kTopologyInputSchemaVersion ||
            ref.json_pointer != expected_pointer || ref.availability != "available" ||
            ref.subject.kind != "fabric_domain" ||
            ref.subject.id != domain.domain_id ||
            ref.subject.fabric_domain_id != domain.domain_id) {
            return fail("F7_TOPOLOGY_DOMAIN_SUBJECT_MISMATCH",
                        "metrics topology_domain_ref must resolve the same typed Fabric domain",
                        "/metrics/system_summary/fabric_domain_utilization/" +
                            std::to_string(index) + "/topology_domain_ref");
        }
    }

    std::map<std::string, size_t> candidate_indices;
    for (size_t index = 0; index < design_space.ranking.size(); ++index) {
        const auto &candidate = design_space.ranking[index];
        if (candidate.candidate_id.empty() ||
            !candidate_indices.emplace(candidate.candidate_id, index).second) {
            return fail("F7_DUPLICATE_CANDIDATE_ID",
                        "candidate IDs must be nonempty and unique",
                        "/design_space/candidates/" + std::to_string(index) + "/candidate_id");
        }
    }
    if (design_space.candidate_count != design_space.ranking.size()) {
        return fail("F7_CANDIDATE_COUNT_MISMATCH",
                    "candidate_count must equal the candidate record count",
                    "/design_space/candidate_count");
    }
    const std::uint64_t expected_promoted_count =
        static_cast<std::uint64_t>(std::count_if(
            design_space.ranking.begin(), design_space.ranking.end(),
            [](const DesignSpaceCandidateReport &candidate) { return candidate.promoted_to_des; }));
    if (design_space.promoted_candidate_count != expected_promoted_count) {
        return fail("F7_PROMOTED_CANDIDATE_COUNT_MISMATCH",
                    "promoted_candidate_count must equal the number of DES-promoted candidates",
                    "/design_space/promoted_candidate_count");
    }
    std::set<std::uint64_t> analytical_ranks;
    std::set<std::uint64_t> final_ranks;
    for (size_t index = 0; index < design_space.ranking.size(); ++index) {
        const auto &candidate = design_space.ranking[index];
        const std::uint64_t expected_final_rank = static_cast<std::uint64_t>(index) + 1;
        if (candidate.analytical_rank == 0 ||
            candidate.analytical_rank > design_space.candidate_count ||
            !analytical_ranks.insert(candidate.analytical_rank).second ||
            candidate.final_rank != expected_final_rank ||
            !final_ranks.insert(candidate.final_rank).second) {
            return fail("F7_RANK_PERMUTATION_INVALID",
                        "analytical and final ranks must be one-based permutations, and ranking "
                        "order must agree with final_rank",
                        "/design_space/candidates/" + std::to_string(index) + "/final_rank");
        }
    }

    std::map<std::string, std::set<std::string>> dominance_edges;
    std::uint64_t replayed_candidate_transfer_count = 0;
    for (size_t index = 0; index < design_space.ranking.size(); ++index) {
        const auto &candidate = design_space.ranking[index];
        const std::string prefix = "/design_space/candidates/" + std::to_string(index);
        const std::string pointer = "/candidates/" + std::to_string(index);
        if (candidate.pareto_front_id != design_space.pareto_front_id ||
            candidate.objective_set_id != design_space.objective_set_id) {
            return fail("F7_PARETO_IDENTITY_MISMATCH",
                        "candidate Pareto and objective-set identities must match the report",
                        prefix + "/pareto_front_id");
        }
        if (candidate.subject_refs.size() != 1 ||
            candidate.subject_refs.front().kind != "candidate" ||
            candidate.subject_refs.front().id != candidate.candidate_id ||
            candidate.subject_refs.front().candidate_id != candidate.candidate_id) {
            return fail("F7_CANDIDATE_SUBJECT_MISMATCH",
                        "candidate subject_refs must identify the candidate record", prefix +
                            "/subject_refs");
        }
        const auto valid_candidate_ref = [&](const StructuredEvidenceRef &ref) {
            return ref.run_id == design_space.run_id && ref.artifact_id == "design-space" &&
                   ref.schema_identity == design_space.schema_version &&
                   ref.json_pointer == pointer && ref.availability == "available" &&
                   ref.subject.kind == "candidate" &&
                   ref.subject.id == candidate.candidate_id &&
                   ref.subject.candidate_id == candidate.candidate_id;
        };
        if (candidate.evidence_refs.size() != 1 ||
            !valid_candidate_ref(candidate.evidence_refs.front()) ||
            !valid_candidate_ref(candidate.navigation.record_ref)) {
            return fail("F7_WRONG_CANDIDATE_JSON_POINTER",
                        "candidate EvidenceRefs must resolve the unique candidate record",
                        prefix + "/evidence_refs");
        }
        if (candidate.navigation.navigation_scope != "artifact_record" ||
            !candidate.navigation.bridge_run_id.empty() ||
            candidate.navigation.backend_run_instance_id.empty() ||
            candidate.navigation.parent_run_id != design_space.run_id ||
            candidate.navigation.candidate_id != candidate.candidate_id) {
            return fail("F7_CANDIDATE_NAVIGATION_INVALID",
                        "backend run instances must remain artifact_record navigation and must not "
                        "be exposed as Bridge runs",
                        prefix + "/navigation");
        }
        if (candidate.validation_lane != design_space.validation_lane ||
            candidate.evidence_tier != design_space.evidence_tier ||
            candidate.claim_scope_summary != design_space.claim_scope_summary) {
            return fail("F7_CANDIDATE_PROVENANCE_MISMATCH",
                        "candidate evidence and claim scope must match the bounded report-level "
                        "provenance",
                        prefix + "/evidence_tier");
        }
        if ((candidate.requested_fidelity != "analytical" &&
             candidate.requested_fidelity != "des") ||
            (candidate.resolved_fidelity != "analytical" &&
             candidate.resolved_fidelity != "des")) {
            return fail("F7_FIDELITY_PROMOTION_REJECTED",
                        "S6 design-space candidates may resolve only to Analytical or DES",
                        prefix + "/resolved_fidelity");
        }
        const bool promotion_contract_closed =
            candidate.metric_source == "candidate_run_instance" &&
            !candidate.analytical_run_instance_id.empty() &&
            ((candidate.promoted_to_des && candidate.requested_fidelity == "des" &&
              candidate.resolved_fidelity == "des" &&
              !candidate.des_run_instance_id.empty() &&
              candidate.des_refinement_link ==
                  "CandidateRun:" + candidate.des_run_instance_id &&
              candidate.navigation.backend_run_instance_id == candidate.des_run_instance_id) ||
             (!candidate.promoted_to_des && candidate.requested_fidelity == "analytical" &&
              candidate.resolved_fidelity == "analytical" &&
              candidate.des_run_instance_id.empty() && candidate.des_refinement_link.empty() &&
              candidate.navigation.backend_run_instance_id ==
                  candidate.analytical_run_instance_id));
        if (!promotion_contract_closed) {
            return fail("F7_FIDELITY_PROMOTION_INCONSISTENT",
                        "promotion status, requested and resolved fidelity, run instances, "
                        "refinement link, and navigation must identify the executed solver",
                        prefix + "/promoted_to_des");
        }
        if (!std::isfinite(candidate.screening_score) ||
            !std::isfinite(candidate.projected_ttft_us) ||
            !std::isfinite(candidate.projected_tpot_us) ||
            !std::isfinite(candidate.projected_p95_latency_us) ||
            !std::isfinite(candidate.projected_p99_latency_us) ||
            !std::isfinite(candidate.projected_throughput_requests_per_second) ||
            !std::isfinite(candidate.p95_deterministic_lower_us) ||
            !std::isfinite(candidate.p95_deterministic_upper_us) ||
            !std::isfinite(candidate.p99_deterministic_lower_us) ||
            !std::isfinite(candidate.p99_deterministic_upper_us) ||
            std::any_of(candidate.subsystem_attribution.begin(),
                        candidate.subsystem_attribution.end(),
                        [](const DesignSpaceSubsystemAttribution &attribution) {
                            return !std::isfinite(attribution.score_ps);
                        })) {
            return fail("F7_NONFINITE_CANDIDATE_VALUE",
                        "every serialized candidate numeric value must be finite", prefix);
        }
        if (candidate.screening_score < 0.0 || candidate.projected_ttft_us < 0.0 ||
            candidate.projected_tpot_us < 0.0 || candidate.projected_p95_latency_us < 0.0 ||
            candidate.projected_p99_latency_us < 0.0 ||
            candidate.projected_throughput_requests_per_second < 0.0 ||
            candidate.p95_deterministic_lower_us < 0.0 ||
            candidate.p95_deterministic_upper_us < candidate.p95_deterministic_lower_us ||
            candidate.projected_p95_latency_us < candidate.p95_deterministic_lower_us ||
            candidate.projected_p95_latency_us > candidate.p95_deterministic_upper_us ||
            candidate.p99_deterministic_lower_us < 0.0 ||
            candidate.p99_deterministic_upper_us < candidate.p99_deterministic_lower_us ||
            candidate.projected_p99_latency_us < candidate.p99_deterministic_lower_us ||
            candidate.projected_p99_latency_us > candidate.p99_deterministic_upper_us ||
            std::any_of(candidate.subsystem_attribution.begin(),
                        candidate.subsystem_attribution.end(),
                        [](const DesignSpaceSubsystemAttribution &attribution) {
                            return attribution.score_ps < 0.0;
                        })) {
            return fail("F7_CANDIDATE_VALUE_RANGE_INVALID",
                        "candidate latency, throughput, attribution, and deterministic bounds "
                        "must be nonnegative and internally ordered",
                        prefix);
        }
        const std::set<std::string> supported_s6_attribution_reasons = {
            "candidate_run_instance", "fabric_candidate", "fabric_parameters", "release_interval"};
        if (std::any_of(candidate.subsystem_attribution.begin(),
                        candidate.subsystem_attribution.end(),
                        [&](const DesignSpaceSubsystemAttribution &attribution) {
                            return attribution.subsystem != "S6" || attribution.reason.empty() ||
                                   attribution.detail.empty() ||
                                   supported_s6_attribution_reasons.count(attribution.reason) != 1;
                        })) {
            return fail("F7_ATTRIBUTION_SCOPE_MISMATCH",
                        "S6-only candidate attribution must name an executed Fabric cause",
                        prefix + "/subsystem_attribution");
        }

        std::set<std::string> objective_ids;
        size_t p99_objective_count = 0;
        size_t throughput_objective_count = 0;
        bool objectives_complete = candidate.objectives.size() == 2;
        for (size_t objective_index = 0; objective_index < candidate.objectives.size();
             ++objective_index) {
            const auto &objective = candidate.objectives[objective_index];
            if (objective.objective_id.empty() ||
                !objective_ids.insert(objective.objective_id).second ||
                (objective.metric_kind != "p99_latency" && objective.metric_kind != "throughput") ||
                (objective.direction != "minimize" && objective.direction != "maximize") ||
                !std::isfinite(objective.value) ||
                (objective.availability != "available" && objective.availability != "missing" &&
                 objective.availability != "not_applicable" &&
                 objective.availability != "not_covered")) {
                return fail("F7_PARETO_OBJECTIVE_INVALID",
                            "objective IDs, directions, and availability must be declared",
                            prefix + "/objectives/" + std::to_string(objective_index));
            }
            if (objective.unit.empty()) {
                return fail("F7_OBJECTIVE_UNIT_MISSING", "objective unit must be explicit",
                            prefix + "/objectives/" + std::to_string(objective_index) +
                                "/unit");
            }
            p99_objective_count += objective.metric_kind == "p99_latency" ? 1U : 0U;
            throughput_objective_count += objective.metric_kind == "throughput" ? 1U : 0U;
            if ((objective.metric_kind == "p99_latency" &&
                 (objective.direction != "minimize" || objective.unit != "us")) ||
                (objective.metric_kind == "throughput" &&
                 (objective.direction != "maximize" ||
                  objective.unit != "requests_per_second"))) {
                return fail("F7_PARETO_OBJECTIVE_DIRECTION_MISMATCH",
                            "objective direction and unit must match the declared metric kind",
                            prefix + "/objectives/" + std::to_string(objective_index) +
                                "/direction");
            }
            if (objective.availability == "available" &&
                ((objective.metric_kind == "p99_latency" &&
                  objective.value != candidate.projected_p99_latency_us) ||
                 (objective.metric_kind == "throughput" &&
                  objective.value != candidate.projected_throughput_requests_per_second))) {
                return fail("F7_OBJECTIVE_VALUE_MISMATCH",
                            "Pareto objective values must equal the candidate projected metrics",
                            prefix + "/objectives/" + std::to_string(objective_index) + "/value");
            }
            objectives_complete = objectives_complete && objective.availability == "available";
            const auto &ref = objective.evidence_ref;
            const std::string expected_pointer = pointer + "/objectives/" +
                                                 std::to_string(objective_index);
            if (ref.run_id != design_space.run_id || ref.artifact_id != "design-space" ||
                ref.schema_identity != design_space.schema_version ||
                ref.json_pointer != expected_pointer ||
                ref.availability != objective.availability || ref.subject.kind != "objective" ||
                ref.subject.id != candidate.candidate_id + "::" + objective.objective_id ||
                ref.subject.objective_id !=
                    candidate.candidate_id + "::" + objective.objective_id) {
                return fail("F7_DANGLING_OBJECTIVE_EVIDENCE_REF",
                            "objective evidence must resolve its candidate-owned record",
                            prefix + "/objectives/" + std::to_string(objective_index) +
                                "/evidence_ref");
            }
        }
        if (p99_objective_count != 1 || throughput_objective_count != 1 ||
            candidate.objectives.size() != 2) {
            return fail("F7_PARETO_OBJECTIVE_SET_INVALID",
                        "each S6_only candidate must declare exactly one p99 latency and one "
                        "throughput objective",
                        prefix + "/objectives");
        }
        if ((candidate.pareto_membership != "member" &&
             candidate.pareto_membership != "not_member" &&
             candidate.pareto_membership != "not_evaluated") ||
            (!objectives_complete && candidate.pareto_membership != "not_evaluated")) {
            return fail("F7_MISSING_OBJECTIVE_PARETO_PROMOTION",
                        "a candidate with missing objectives cannot be classified as Pareto or "
                        "dominated",
                        prefix + "/pareto_member");
        }

        struct ExecutedS6KnobSpec {
            const char *value_type;
            const char *unit;
            const char *availability;
        };
        const std::map<std::string, ExecutedS6KnobSpec> supported_knobs = {
            {"bandwidth", {"real", "Gbit/s", "available"}},
            {"base_latency", {"real", "us", "available"}},
            {"oversubscription", {"real", "unitless", "available"}},
            {"queue_factor", {"real", "unitless", "available"}},
            {"congestion_factor", {"real", "unitless", "available"}},
            {"request_count", {"uint64", "count", "available"}},
            {"message_bytes", {"uint64", "bytes", "available"}},
            {"release_interval", {"uint64", "ps", "available"}},
            {"topology_domain_id", {"string", "unitless", "available"}},
            {"topology_domain_kind", {"string", "unitless", "available"}},
            {"participant_count", {"uint64", "count", "available"}},
            {"module_binding", {"string", "unitless", "available"}},
            {"routing_policy", {"string", "unitless", "not_applicable"}},
            {"collective_algorithm", {"string", "unitless", "not_applicable"}},
        };
        const std::map<std::string, std::string> fixed_string_knobs = {
            {"topology_domain_id", "candidate-domain"},
            {"topology_domain_kind", "scale_up"},
            {"module_binding", "candidate-execution"},
        };
        struct ParsedUint64Knob {
            std::array<std::uint64_t, 3> values{};
        };
        struct ParsedRealKnob {
            std::array<double, 3> values{};
        };
        std::map<std::string, ParsedUint64Knob> parsed_uint64_knobs;
        std::map<std::string, ParsedRealKnob> parsed_real_knobs;
        std::set<std::string> knob_ids;
        for (size_t knob_index = 0; knob_index < candidate.executed_s6_knobs.size();
             ++knob_index) {
            const auto &knob = candidate.executed_s6_knobs[knob_index];
            const auto supported_knob = supported_knobs.find(knob.knob_id);
            if (knob.knob_id.empty() || !knob_ids.insert(knob.knob_id).second ||
                knob.subsystem != "S6" || knob.unit.empty() ||
                (knob.value_type != "uint64" && knob.value_type != "real" &&
                 knob.value_type != "string") ||
                (knob.availability != "available" &&
                 knob.availability != "not_applicable" &&
                 knob.availability != "unresolved_not_executed")) {
                return fail("F7_EXECUTED_S6_KNOB_INVALID",
                            "executed S6 knobs require unique IDs, units, and availability",
                            prefix + "/executed_s6_knobs/" + std::to_string(knob_index));
            }
            if (supported_knob == supported_knobs.end() ||
                knob.value_type != supported_knob->second.value_type ||
                knob.unit != supported_knob->second.unit ||
                knob.availability != supported_knob->second.availability) {
                return fail("F7_EXECUTED_S6_KNOB_SET_INVALID",
                            "executed S6 knobs must match the supported ID, type, unit, and "
                            "availability contract",
                            prefix + "/executed_s6_knobs/" + std::to_string(knob_index));
            }
            if (knob.availability == "available" &&
                (knob.value.empty() || knob.requested_value.empty() ||
                 knob.resolved_value.empty())) {
                return fail("F7_EXECUTED_S6_KNOB_VALUE_MISSING",
                            "available executed S6 knobs require requested and resolved values",
                            prefix + "/executed_s6_knobs/" + std::to_string(knob_index) +
                                "/value");
            }
            if (knob.availability != "available" &&
                (!knob.value.empty() || !knob.requested_value.empty() ||
                 !knob.resolved_value.empty())) {
                return fail("F7_EXECUTED_S6_KNOB_ABSENCE_INVALID",
                            "unavailable knobs must not carry an executed value",
                            prefix + "/executed_s6_knobs/" + std::to_string(knob_index) +
                                "/value");
            }
            const std::string stable_knob_id =
                candidate.candidate_id + "::" + knob.knob_id;
            const std::string knob_pointer =
                pointer + "/executed_s6_knobs/" + std::to_string(knob_index);
            const auto valid_knob_ref = [&](const StructuredEvidenceRef &ref,
                                            const std::string &suffix) {
                return ref.run_id == design_space.run_id &&
                       ref.artifact_id == "design-space" &&
                       ref.schema_identity == design_space.schema_version &&
                       ref.json_pointer == knob_pointer + suffix &&
                       ref.availability == knob.availability &&
                       ref.subject.kind == "executed_s6_knob" &&
                       ref.subject.id == stable_knob_id &&
                       ref.subject.knob_id == stable_knob_id;
            };
            if (!valid_knob_ref(knob.source_ref, "/requested_value") ||
                !valid_knob_ref(knob.evidence_ref, "/resolved_value")) {
                return fail("F7_DANGLING_EXECUTED_S6_KNOB_REF",
                            "executed S6 knob references must resolve the candidate-owned values",
                            prefix + "/executed_s6_knobs/" + std::to_string(knob_index));
            }
            if (knob.availability == "available" && knob.value != knob.resolved_value) {
                return fail("F7_EXECUTED_S6_KNOB_RESOLUTION_MISMATCH",
                            "executed knob value must equal its resolved value",
                            prefix + "/executed_s6_knobs/" + std::to_string(knob_index) +
                                "/resolved_value");
            }
            const auto parse_uint64 = [](const std::string &token, std::uint64_t &parsed) {
                const auto converted =
                    std::from_chars(token.data(), token.data() + token.size(), parsed);
                return !token.empty() && converted.ec == std::errc{} &&
                       converted.ptr == token.data() + token.size() &&
                       token == std::to_string(parsed);
            };
            const auto parse_real = [](const std::string &token, double &parsed) {
                try {
                    const JsonValue value = JsonParser(token).parse();
                    if (!value.is_number() || !std::isfinite(value.as_number())) {
                        return false;
                    }
                    parsed = value.as_number();
                    return true;
                } catch (const std::exception &) {
                    return false;
                }
            };
            if (knob.availability == "available" && knob.value_type == "uint64") {
                std::uint64_t value = 0;
                std::uint64_t requested = 0;
                std::uint64_t resolved = 0;
                if (!parse_uint64(knob.value, value) ||
                    !parse_uint64(knob.requested_value, requested) ||
                    !parse_uint64(knob.resolved_value, resolved)) {
                    return fail("F7_UINT64_NOT_LOSSLESS",
                                "every uint64 knob field must be an exact unsigned 64-bit integer",
                                prefix + "/executed_s6_knobs/" +
                                    std::to_string(knob_index));
                }
                const auto fits_execution_size = [](const std::uint64_t candidate_value) {
                    return candidate_value <=
                           static_cast<std::uint64_t>(
                               std::numeric_limits<std::size_t>::max());
                };
                const auto all_values = [&](const auto &predicate) {
                    return predicate(value) && predicate(requested) && predicate(resolved);
                };
                bool semantic_range_valid = true;
                if (knob.knob_id == "request_count") {
                    semantic_range_valid = all_values([&](const std::uint64_t candidate_value) {
                        return candidate_value > 0 && fits_execution_size(candidate_value) &&
                               candidate_value <= kMaxDesignSpaceManifestTransfers;
                    });
                } else if (knob.knob_id == "message_bytes") {
                    semantic_range_valid = all_values([&](const std::uint64_t candidate_value) {
                        return candidate_value > 0 && fits_execution_size(candidate_value);
                    });
                } else if (knob.knob_id == "participant_count") {
                    semantic_range_valid = value == 2 && requested == 2 && resolved == 2;
                }
                if (!semantic_range_valid) {
                    return fail("F7_UINT64_VALUE_RANGE_INVALID",
                                "integer executed S6 knobs must satisfy positive request and "
                                "message sizes, the bounded request budget, and the fixed "
                                "two-participant execution contract",
                                prefix + "/executed_s6_knobs/" +
                                    std::to_string(knob_index));
                }
                parsed_uint64_knobs.emplace(
                    knob.knob_id,
                    ParsedUint64Knob{{value, requested, resolved}});
            }
            if (knob.availability == "available" && knob.value_type == "real") {
                double value = 0.0;
                double requested = 0.0;
                double resolved = 0.0;
                if (!parse_real(knob.value, value) ||
                    !parse_real(knob.requested_value, requested) ||
                    !parse_real(knob.resolved_value, resolved)) {
                    return fail("F7_REAL_VALUE_INVALID",
                                "every real knob field must be a finite numeric token",
                                prefix + "/executed_s6_knobs/" +
                                    std::to_string(knob_index));
                }
                const auto in_range = [](const double candidate_value, const double minimum,
                                         const double maximum) {
                    return candidate_value >= minimum && candidate_value <= maximum;
                };
                bool semantic_range_valid = false;
                if (knob.knob_id == "bandwidth") {
                    semantic_range_valid = in_range(requested, 0.000001, 100000.0) &&
                                           value > 0.0 && value <= 100000.0 && resolved > 0.0 &&
                                           resolved <= 100000.0;
                } else if (knob.knob_id == "base_latency") {
                    semantic_range_valid = in_range(value, 0.0, 1000000.0) &&
                                           in_range(requested, 0.0, 1000000.0) &&
                                           in_range(resolved, 0.0, 1000000.0);
                } else if (knob.knob_id == "oversubscription") {
                    semantic_range_valid = in_range(value, 1.0, 1000000.0) &&
                                           in_range(requested, 1.0, 1000000.0) &&
                                           in_range(resolved, 1.0, 1000000.0);
                } else if (knob.knob_id == "queue_factor") {
                    semantic_range_valid = value == 0.25 && requested == 0.25 &&
                                           resolved == 0.25;
                } else if (knob.knob_id == "congestion_factor") {
                    semantic_range_valid = value == 0.10 && requested == 0.10 &&
                                           resolved == 0.10;
                }
                if (!semantic_range_valid) {
                    return fail("F7_REAL_VALUE_RANGE_INVALID",
                                "real executed S6 knobs must remain within the candidate "
                                "execution bounds",
                                prefix + "/executed_s6_knobs/" +
                                    std::to_string(knob_index));
                }
                parsed_real_knobs.emplace(knob.knob_id,
                                          ParsedRealKnob{{value, requested, resolved}});
            }
            if (knob.availability == "available" && knob.value_type == "string") {
                const auto fixed_string_knob = fixed_string_knobs.find(knob.knob_id);
                if (fixed_string_knob == fixed_string_knobs.end() ||
                    knob.requested_value != knob.resolved_value ||
                    knob.resolved_value != fixed_string_knob->second) {
                    return fail("F7_KNOB_RESOLUTION_SEMANTICS_MISMATCH",
                                "available string knobs must resolve unchanged to their fixed "
                                "candidate execution values",
                                prefix + "/executed_s6_knobs/" + std::to_string(knob_index) +
                                    "/resolved_value");
                }
            }
        }
        if (knob_ids.size() != supported_knobs.size()) {
            return fail("F7_EXECUTED_S6_KNOB_SET_INVALID",
                        "every candidate must expose the complete supported executed S6 knob set",
                        prefix + "/executed_s6_knobs");
        }
        const auto timeline_is_representable = [&](const std::size_t value_index) {
            const std::uint64_t request_count =
                parsed_uint64_knobs.at("request_count").values[value_index];
            const std::uint64_t message_bytes =
                parsed_uint64_knobs.at("message_bytes").values[value_index];
            const std::uint64_t release_interval_ps =
                parsed_uint64_knobs.at("release_interval").values[value_index];
            const double bandwidth_gbps =
                parsed_real_knobs.at("bandwidth").values[value_index];
            const double base_latency_us =
                parsed_real_knobs.at("base_latency").values[value_index];
            const double oversubscription =
                parsed_real_knobs.at("oversubscription").values[value_index];
            const bool release_time_overflows =
                request_count > 1 && release_interval_ps != 0 &&
                request_count - 1 >
                    std::numeric_limits<std::uint64_t>::max() / release_interval_ps;
            if (release_time_overflows) {
                return false;
            }
            const long double serialization_time_ps =
                static_cast<long double>(message_bytes) * 8000.0L *
                static_cast<long double>(oversubscription) /
                static_cast<long double>(bandwidth_gbps);
            const long double service_time_ps =
                static_cast<long double>(base_latency_us) * 1000000.0L +
                std::max(1.0L, std::ceil(serialization_time_ps));
            const long double last_release_time_ps =
                static_cast<long double>(request_count - 1) *
                static_cast<long double>(release_interval_ps);
            const long double conservative_finish_time_ps =
                last_release_time_ps + static_cast<long double>(request_count) *
                                           service_time_ps * 1.35L;
            return std::isfinite(conservative_finish_time_ps) &&
                   conservative_finish_time_ps <= static_cast<long double>(
                                                      std::numeric_limits<std::uint64_t>::max());
        };
        for (std::size_t value_index = 0; value_index < 3; ++value_index) {
            if (!timeline_is_representable(value_index)) {
                return fail("F7_EXECUTION_TIMELINE_OVERFLOW",
                            "executed, requested, and resolved S6 knob combinations must fit "
                            "the release and conservative candidate finish timeline",
                            prefix + "/executed_s6_knobs");
            }
        }
        const auto uint64_resolution_changed = std::find_if(
            parsed_uint64_knobs.begin(), parsed_uint64_knobs.end(),
            [](const auto &entry) { return entry.second.values[1] != entry.second.values[2]; });
        const auto real_resolution_changed =
            std::find_if(parsed_real_knobs.begin(), parsed_real_knobs.end(), [](const auto &entry) {
                return entry.first != "bandwidth" &&
                       entry.second.values[1] != entry.second.values[2];
            });
        if (uint64_resolution_changed != parsed_uint64_knobs.end() ||
            real_resolution_changed != parsed_real_knobs.end()) {
            return fail("F7_KNOB_RESOLUTION_SEMANTICS_MISMATCH",
                        "available S6 knobs other than DES bandwidth must resolve unchanged "
                        "from their requested values",
                        prefix + "/executed_s6_knobs");
        }
        const auto &bandwidth_values = parsed_real_knobs.at("bandwidth").values;
        const double requested_bandwidth = bandwidth_values[1];
        const double resolved_bandwidth = bandwidth_values[2];
        const double requested_oversubscription =
            parsed_real_knobs.at("oversubscription").values[1];
        const double expected_resolved_bandwidth =
            candidate.resolved_fidelity == "des" ? requested_bandwidth / requested_oversubscription
                                                 : requested_bandwidth;
        const double bandwidth_tolerance = std::max(1.0, std::abs(expected_resolved_bandwidth)) *
                                           std::numeric_limits<double>::epsilon() * 8.0;
        if (std::abs(resolved_bandwidth - expected_resolved_bandwidth) > bandwidth_tolerance) {
            return fail("F7_KNOB_RESOLUTION_SEMANTICS_MISMATCH",
                        "Analytical bandwidth must resolve unchanged and DES bandwidth must "
                        "resolve as requested bandwidth divided by requested oversubscription",
                        prefix + "/executed_s6_knobs/bandwidth/resolved_value");
        }

        const std::uint64_t replay_request_count =
            parsed_uint64_knobs.at("request_count").values[1];
        const std::uint64_t replay_run_count = candidate.promoted_to_des ? 2 : 1;
        if (replay_request_count >
            (kMaxDesignSpaceManifestTransfers - replayed_candidate_transfer_count) /
                replay_run_count) {
            return fail("F7_CANDIDATE_EXECUTION_BUDGET_EXCEEDED",
                        "candidate metric replay must fit the bounded aggregate Analytical and "
                        "DES transfer budget",
                        prefix + "/executed_s6_knobs/request_count");
        }
        replayed_candidate_transfer_count += replay_request_count * replay_run_count;

        const std::string analytical_prefix = candidate.candidate_id + "::analytical::";
        if (candidate.analytical_run_instance_id.compare(0, analytical_prefix.size(),
                                                         analytical_prefix) != 0) {
            return fail("F7_CANDIDATE_RUN_EVIDENCE_MISMATCH",
                        "candidate run instance IDs must bind the candidate and fidelity",
                        prefix + "/analytical_run_instance_id");
        }
        const std::string input_digest =
            candidate.analytical_run_instance_id.substr(analytical_prefix.size());
        const std::string expected_des_run_instance_id =
            candidate.candidate_id + "::des::" + input_digest;
        if (input_digest.empty() ||
            (candidate.promoted_to_des &&
             candidate.des_run_instance_id != expected_des_run_instance_id)) {
            return fail("F7_CANDIDATE_RUN_EVIDENCE_MISMATCH",
                        "Analytical and DES run instances must bind one candidate input digest",
                        prefix + "/des_run_instance_id");
        }

        GeneratedCandidate replay_candidate;
        replay_candidate.candidate_id = candidate.candidate_id;
        replay_candidate.canonical_digest = input_digest;
        replay_candidate.values = {
            {"bandwidth_gbps",
             canonical_candidate_number(parsed_real_knobs.at("bandwidth").values[1])},
            {"latency_us",
             canonical_candidate_number(parsed_real_knobs.at("base_latency").values[1])},
            {"oversubscription_factor",
             canonical_candidate_number(parsed_real_knobs.at("oversubscription").values[1])},
            {"request_count", std::to_string(replay_request_count)},
            {"message_bytes", std::to_string(parsed_uint64_knobs.at("message_bytes").values[1])},
            {"release_interval_ps",
             std::to_string(parsed_uint64_knobs.at("release_interval").values[1])},
        };
        if (input_digest != candidate_values_digest(replay_candidate.values)) {
            return fail("F7_CANDIDATE_RUN_EVIDENCE_MISMATCH",
                        "candidate run input digest must equal the canonical validated S6 knob "
                        "tuple digest",
                        prefix + "/analytical_run_instance_id");
        }
        CandidateRunInstance analytical_replay;
        CandidateRunInstance resolved_replay;
        try {
            analytical_replay = replay_s6_candidate_run(replay_candidate, FidelityTier::Analytical);
            resolved_replay = candidate.promoted_to_des
                                  ? replay_s6_candidate_run(replay_candidate, FidelityTier::DES)
                                  : analytical_replay;
        } catch (const std::exception &) {
            return fail("F7_CANDIDATE_RUN_EVIDENCE_MISMATCH",
                        "validated S6 knobs must reproduce a successful candidate run",
                        prefix + "/executed_s6_knobs");
        }
        bool expected_state_divergence = false;
        std::size_t expected_divergence_index = 0;
        if (candidate.promoted_to_des) {
            const std::size_t common = std::min(analytical_replay.state_digests.size(),
                                                resolved_replay.state_digests.size());
            for (std::size_t state = 0; state < common; ++state) {
                if (analytical_replay.state_digests[state] !=
                    resolved_replay.state_digests[state]) {
                    expected_state_divergence = true;
                    expected_divergence_index = state;
                    break;
                }
            }
            if (!expected_state_divergence &&
                analytical_replay.state_digests.size() != resolved_replay.state_digests.size()) {
                expected_state_divergence = true;
                expected_divergence_index = common;
            }
        }
        if (candidate.screening_score != analytical_replay.p99_latency_us.point ||
            candidate.projected_ttft_us != 0.0 || candidate.projected_tpot_us != 0.0 ||
            candidate.ttft_available || candidate.tpot_available ||
            candidate.projected_p95_latency_us != resolved_replay.p95_latency_us.point ||
            candidate.projected_p99_latency_us != resolved_replay.p99_latency_us.point ||
            candidate.projected_throughput_requests_per_second !=
                resolved_replay.throughput_requests_per_second.point ||
            candidate.p95_deterministic_lower_us != resolved_replay.p95_latency_us.lower ||
            candidate.p95_deterministic_upper_us != resolved_replay.p95_latency_us.upper ||
            candidate.p99_deterministic_lower_us != resolved_replay.p99_latency_us.lower ||
            candidate.p99_deterministic_upper_us != resolved_replay.p99_latency_us.upper ||
            candidate.comparison_state_schema != resolved_replay.state_schema ||
            candidate.stop_reason != resolved_replay.stop_reason ||
            candidate.has_first_state_divergence != expected_state_divergence ||
            candidate.first_state_divergence_index != expected_divergence_index) {
            return fail("F7_CANDIDATE_RUN_EVIDENCE_MISMATCH",
                        "candidate metrics, bounds, availability, and comparison state must be "
                        "recomputed from the validated executed S6 knob tuple",
                        prefix);
        }

        std::set<std::string> dominated_by;
        for (const std::string &other : candidate.dominated_by_candidate_ids) {
            if (other == candidate.candidate_id || candidate_indices.count(other) == 0 ||
                !dominated_by.insert(other).second) {
                return fail("F7_INVALID_DOMINATED_BY_CANDIDATE_ID",
                            "dominated_by_candidate_ids must be unique, non-self, and resolvable",
                            prefix + "/dominated_by_candidate_ids");
            }
            dominance_edges[candidate.candidate_id].insert(other);
        }
        if ((candidate.pareto_membership == "member" && !dominated_by.empty()) ||
            (candidate.pareto_membership == "not_member" && dominated_by.empty())) {
            return fail("F7_PARETO_MEMBERSHIP_INCONSISTENT",
                        "Pareto membership must agree with declared dominance edges",
                        prefix + "/pareto_member");
        }
    }

    std::vector<const DesignSpaceCandidateReport *> analytical_order;
    std::vector<const DesignSpaceCandidateReport *> final_order;
    analytical_order.reserve(design_space.ranking.size());
    final_order.reserve(design_space.ranking.size());
    for (const auto &candidate : design_space.ranking) {
        analytical_order.push_back(&candidate);
        final_order.push_back(&candidate);
    }
    std::sort(analytical_order.begin(), analytical_order.end(), [](const auto *left,
                                                                   const auto *right) {
        if (left->screening_score != right->screening_score) {
            return left->screening_score < right->screening_score;
        }
        return left->candidate_id < right->candidate_id;
    });
    std::sort(final_order.begin(), final_order.end(), [](const auto *left, const auto *right) {
        if (left->projected_p99_latency_us != right->projected_p99_latency_us) {
            return left->projected_p99_latency_us < right->projected_p99_latency_us;
        }
        return left->candidate_id < right->candidate_id;
    });
    for (size_t index = 0; index < design_space.ranking.size(); ++index) {
        const std::uint64_t expected_rank = static_cast<std::uint64_t>(index) + 1;
        if (analytical_order[index]->analytical_rank != expected_rank ||
            final_order[index]->final_rank != expected_rank) {
            return fail("F7_RANK_SCORE_MISMATCH",
                        "analytical and final ranks must be derived from the Analytical and "
                        "resolved p99 scores with candidate_id as the deterministic tie-breaker",
                        "/design_space/candidates");
        }
    }

    for (const auto &candidate : design_space.ranking) {
        std::set<std::string> dominates;
        for (const std::string &other : candidate.dominates_candidate_ids) {
            if (other == candidate.candidate_id || candidate_indices.count(other) == 0 ||
                !dominates.insert(other).second) {
                return fail("F7_INVALID_DOMINATES_CANDIDATE_ID",
                            "dominates_candidate_ids must be unique, non-self, and resolvable",
                            "/design_space/candidates/" +
                                std::to_string(candidate_indices.at(candidate.candidate_id)) +
                                "/dominates_candidate_ids");
            }
            const auto &target = design_space.ranking[candidate_indices.at(other)];
            if (std::find(target.dominated_by_candidate_ids.begin(),
                          target.dominated_by_candidate_ids.end(),
                          candidate.candidate_id) == target.dominated_by_candidate_ids.end()) {
                return fail("F7_DOMINANCE_RECIPROCITY_MISMATCH",
                            "dominates and dominated_by declarations must be reciprocal",
                            "/design_space/candidates/" +
                                std::to_string(candidate_indices.at(candidate.candidate_id)) +
                                "/dominates_candidate_ids");
            }
        }
    }

    std::set<std::string> visiting;
    std::set<std::string> visited;
    std::function<bool(const std::string &)> has_cycle = [&](const std::string &candidate_id) {
        if (visiting.count(candidate_id) != 0) {
            return true;
        }
        if (visited.count(candidate_id) != 0) {
            return false;
        }
        visiting.insert(candidate_id);
        for (const std::string &next : dominance_edges[candidate_id]) {
            if (has_cycle(next)) {
                return true;
            }
        }
        visiting.erase(candidate_id);
        visited.insert(candidate_id);
        return false;
    };
    for (const auto &[candidate_id, index] : candidate_indices) {
        static_cast<void>(index);
        if (has_cycle(candidate_id)) {
            return fail("F7_DOMINANCE_CYCLE", "dominance relationships must be acyclic",
                        "/design_space/candidates");
        }
    }

    const auto objectives_are_complete = [](const DesignSpaceCandidateReport &candidate) {
        return candidate.objectives.size() >= 2 &&
               std::all_of(candidate.objectives.begin(), candidate.objectives.end(),
                           [](const DesignSpaceObjective &objective) {
                               return objective.availability == "available" &&
                                      std::isfinite(objective.value);
                           });
    };
    for (size_t left_index = 0; left_index < design_space.ranking.size(); ++left_index) {
        const auto &left = design_space.ranking[left_index];
        if (!objectives_are_complete(left)) {
            continue;
        }
        for (size_t right_index = left_index + 1; right_index < design_space.ranking.size();
             ++right_index) {
            const auto &right = design_space.ranking[right_index];
            if (!objectives_are_complete(right)) {
                continue;
            }
            if (left.objectives.size() != right.objectives.size()) {
                return fail("F7_PARETO_OBJECTIVE_SET_MISMATCH",
                            "comparable candidates must declare the same objective definitions",
                            "/design_space/candidates/" + std::to_string(right_index) +
                                "/objectives");
            }
            for (const auto &left_objective : left.objectives) {
                const auto right_objective =
                    std::find_if(right.objectives.begin(), right.objectives.end(),
                                 [&](const DesignSpaceObjective &objective) {
                                     return objective.objective_id == left_objective.objective_id;
                                 });
                if (right_objective == right.objectives.end() ||
                    right_objective->metric_kind != left_objective.metric_kind ||
                    right_objective->direction != left_objective.direction ||
                    right_objective->unit != left_objective.unit) {
                    return fail(
                        "F7_PARETO_OBJECTIVE_SET_MISMATCH",
                        "comparable candidates must declare the same objective definitions",
                        "/design_space/candidates/" + std::to_string(right_index) +
                            "/objectives");
                }
            }
        }
    }

    const auto objectively_dominates = [](const DesignSpaceCandidateReport &left,
                                          const DesignSpaceCandidateReport &right) {
        bool strictly_better = false;
        for (const auto &left_objective : left.objectives) {
            const auto right_objective =
                std::find_if(right.objectives.begin(), right.objectives.end(),
                             [&](const DesignSpaceObjective &objective) {
                                 return objective.objective_id == left_objective.objective_id;
                             });
            if (right_objective == right.objectives.end()) {
                return false;
            }
            if (left_objective.direction == "minimize") {
                if (left_objective.value > right_objective->value) {
                    return false;
                }
                strictly_better = strictly_better ||
                                  left_objective.value < right_objective->value;
            } else {
                if (left_objective.value < right_objective->value) {
                    return false;
                }
                strictly_better = strictly_better ||
                                  left_objective.value > right_objective->value;
            }
        }
        return strictly_better;
    };
    for (size_t index = 0; index < design_space.ranking.size(); ++index) {
        const auto &candidate = design_space.ranking[index];
        std::set<std::string> expected_dominated_by;
        std::set<std::string> expected_dominates;
        if (objectives_are_complete(candidate)) {
            for (size_t other_index = 0; other_index < design_space.ranking.size(); ++other_index) {
                if (index == other_index ||
                    !objectives_are_complete(design_space.ranking[other_index])) {
                    continue;
                }
                const auto &other = design_space.ranking[other_index];
                if (objectively_dominates(other, candidate)) {
                    expected_dominated_by.insert(other.candidate_id);
                }
                if (objectively_dominates(candidate, other)) {
                    expected_dominates.insert(other.candidate_id);
                }
            }
        }
        const std::set<std::string> declared_dominated_by(
            candidate.dominated_by_candidate_ids.begin(),
            candidate.dominated_by_candidate_ids.end());
        const std::set<std::string> declared_dominates(candidate.dominates_candidate_ids.begin(),
                                                       candidate.dominates_candidate_ids.end());
        if (declared_dominated_by != expected_dominated_by ||
            declared_dominates != expected_dominates) {
            return fail("F7_DOMINANCE_OBJECTIVE_MISMATCH",
                        "declared dominance edges must exactly match the objective directions and "
                        "values",
                        "/design_space/candidates/" + std::to_string(index));
        }
        const bool complete = objectives_are_complete(candidate);
        const std::string expected_membership =
            !complete ? "not_evaluated"
                      : (expected_dominated_by.empty() ? "member" : "not_member");
        const std::string expected_status =
            !complete ? "insufficient_objectives"
                      : (expected_dominated_by.empty() ? "non_dominated" : "dominated");
        const std::string expected_reason =
            !complete ? "missing_or_invalid_objective"
                      : (expected_dominated_by.empty() ? "no_candidate_strictly_dominates"
                                                       : "strict_objective_dominance");
        if (candidate.pareto_membership != expected_membership ||
            candidate.dominance_status != expected_status ||
            candidate.dominance_reason_code != expected_reason) {
            return fail("F7_PARETO_CLASSIFICATION_MISMATCH",
                        "Pareto membership and dominance status must match recomputed objectives",
                        "/design_space/candidates/" + std::to_string(index) +
                            "/pareto_membership");
        }
    }
    std::set<std::string> expected_disagreements;
    for (const auto &candidate : design_space.ranking) {
        if (candidate.promoted_to_des && candidate.analytical_rank != candidate.final_rank) {
            expected_disagreements.insert(candidate.candidate_id);
        }
    }
    std::set<std::string> declared_disagreements;
    for (size_t index = 0; index < design_space.analytical_vs_des_disagreements.size(); ++index) {
        const auto &disagreement = design_space.analytical_vs_des_disagreements[index];
        const auto candidate_index = candidate_indices.find(disagreement.candidate_id);
        if (candidate_index == candidate_indices.end() ||
            !declared_disagreements.insert(disagreement.candidate_id).second) {
            return fail("F7_DISAGREEMENT_CANDIDATE_INVALID",
                        "analytical-versus-DES disagreement records must identify unique "
                        "candidate records",
                        "/design_space/analytical_vs_des_disagreements/" +
                            std::to_string(index) + "/candidate_id");
        }
        const auto &candidate = design_space.ranking[candidate_index->second];
        if (!candidate.promoted_to_des || candidate.analytical_rank == candidate.final_rank ||
            disagreement.analytical_rank != candidate.analytical_rank ||
            disagreement.des_rank != candidate.final_rank || disagreement.detail.empty()) {
            return fail("F7_DISAGREEMENT_RECORD_MISMATCH",
                        "a disagreement must match the promoted candidate's changed Analytical "
                        "and DES ranks",
                        "/design_space/analytical_vs_des_disagreements/" +
                            std::to_string(index));
        }
    }
    if (declared_disagreements != expected_disagreements) {
        return fail("F7_DISAGREEMENT_SET_MISMATCH",
                    "disagreement records must exactly cover promoted candidates whose ranks "
                    "changed after DES refinement",
                    "/design_space/analytical_vs_des_disagreements");
    }
    return contract_success();
}

} // namespace TileSim::Core
