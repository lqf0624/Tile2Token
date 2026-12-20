#include "WindTunnelInternal.h"
#include "Core/CandidateExploration.h"
#include "Core/JsonValue.h"
#include "Core/TextSupport.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace TileSim::Core {

namespace wind_tunnel {

namespace {

struct DesignSpaceManifestCandidate {
    std::string candidate_id;
    std::string name;
    double bandwidth_gbps = 0.0;
    double latency_us = 0.0;
    double oversubscription_factor = 0.0;
    uint64_t request_count = 0;
    uint64_t message_bytes = 0;
    uint64_t release_interval_ps = 0;
    std::string promotion_hint;
    double uncertainty_score = 0.0;
    bool tail_risk = false;
    std::string source_id;
};

struct DesignSpaceCandidateManifest {
    std::string manifest_id;
    std::string source_mode;
    std::string calibration_level;
    std::string allowed_claim_scope;
    std::vector<DesignSpaceManifestCandidate> candidates;
    std::string validation_error;
};

constexpr std::size_t kMaxDesignSpaceManifestCandidates = 256;
constexpr std::size_t kMaxDesignSpaceManifestIdentityLength = 160;
constexpr std::size_t kMaxDesignSpaceCandidateStringLength = 512;
constexpr double kMinDesignSpaceBandwidthGbps = 0.000001;
constexpr double kMaxDesignSpaceBandwidthGbps = 100000.0;
constexpr double kMaxDesignSpaceLatencyUs = 1000000.0;
constexpr double kMaxDesignSpaceOversubscription = 1000000.0;
constexpr double kDesignSpaceDesPromotionUncertaintyThreshold = 0.70;

DesignSpaceCandidateManifest load_design_space_candidate_manifest(
    const std::string &path, const bool des_promotion_enabled) {
    DesignSpaceCandidateManifest manifest;
    if (path.empty()) {
        return manifest;
    }
    try {
        const JsonValue root = JsonParser(read_text_file_or_throw(path)).parse();
        if (!root.is_object()) {
            throw std::runtime_error("manifest root must be an object");
        }
        const JsonObject &object = root.as_object();
        const auto reject_unknown_fields = [](const JsonObject &source,
                                              const std::set<std::string> &allowed,
                                              const std::string &scope) {
            for (const auto &[key, unused] : source) {
                static_cast<void>(unused);
                if (allowed.count(key) == 0) {
                    std::string detail = scope;
                    detail.append(" contains unsupported field: ");
                    detail.append(key);
                    throw std::runtime_error(detail);
                }
            }
        };
        const auto require = [](const JsonObject &source,
                                const std::string &key) -> const JsonValue & {
            const auto found = source.find(key);
            if (found == source.end()) {
                throw std::runtime_error("missing required field: " + key);
            }
            return found->second;
        };
        reject_unknown_fields(object,
                              {"schema_version", "manifest_id", "source_mode", "calibration_level",
                               "allowed_claim_scope", "candidates"},
                              "manifest root");
        const JsonValue &manifest_id = require(object, "manifest_id");
        if (manifest_id.is_string()) {
            manifest.manifest_id = manifest_id.as_string();
        }
        const JsonValue &schema = require(object, "schema_version");
        const JsonValue &source_mode = require(object, "source_mode");
        const JsonValue &calibration_level = require(object, "calibration_level");
        const JsonValue &allowed_claim_scope = require(object, "allowed_claim_scope");
        const JsonValue &candidates = require(object, "candidates");
        if (!schema.is_string() || schema.as_string() != "tilesim.design_space.s6_candidates.v1" ||
            !manifest_id.is_string() || manifest_id.as_string().empty() ||
            manifest_id.as_string().size() > kMaxDesignSpaceManifestIdentityLength ||
            !source_mode.is_string() ||
            trace_source_mode_from_string(source_mode.as_string()) == TraceSourceMode::Unknown ||
            !calibration_level.is_string() ||
            calibration_level_from_string(calibration_level.as_string()) ==
                CalibrationLevel::Unknown ||
            !allowed_claim_scope.is_string() ||
            allowed_claim_scope_from_string(allowed_claim_scope.as_string()) ==
                AllowedClaimScope::Unknown ||
            !candidates.is_array()) {
            throw std::runtime_error(
                "manifest schema, identity, provenance, or candidates type is invalid");
        }
        if (source_mode.as_string() != "synthetic_trace" ||
            calibration_level.as_string() != "uncalibrated" ||
            allowed_claim_scope.as_string() != "exploratory") {
            throw std::runtime_error(
                "S6 design-space candidates currently require synthetic_trace, uncalibrated, "
                "and exploratory provenance");
        }
        manifest.source_mode = source_mode.as_string();
        manifest.calibration_level = calibration_level.as_string();
        manifest.allowed_claim_scope = allowed_claim_scope.as_string();
        if (candidates.as_array().empty() ||
            candidates.as_array().size() > kMaxDesignSpaceManifestCandidates) {
            throw std::runtime_error("candidate count exceeds the bounded manifest budget");
        }
        std::set<std::string> candidate_ids;
        std::set<std::string> candidate_input_digests;
        std::uint64_t total_transfer_count = 0;
        for (const JsonValue &item : candidates.as_array()) {
            if (!item.is_object()) {
                throw std::runtime_error("each candidate must be an object");
            }
            const JsonObject &candidate_object = item.as_object();
            reject_unknown_fields(candidate_object,
                                  {"candidate_id", "name", "bandwidth_gbps", "latency_us",
                                   "oversubscription_factor", "request_count", "message_bytes",
                                   "release_interval_ps", "uncertainty_score", "tail_risk",
                                   "promotion_hint", "source_id"},
                                  "candidate");
            const auto string_field = [&](const std::string &key) {
                const JsonValue &value = require(candidate_object, key);
                if (!value.is_string() || value.as_string().empty() ||
                    value.as_string().size() > kMaxDesignSpaceCandidateStringLength) {
                    throw std::runtime_error(key + " must be a nonempty bounded string");
                }
                return value.as_string();
            };
            const auto number_field = [&](const std::string &key) {
                const JsonValue &value = require(candidate_object, key);
                if (!value.is_number() || !std::isfinite(value.as_number())) {
                    throw std::runtime_error(key + " must be a finite number");
                }
                return value.as_number();
            };
            const auto integer_field = [&](const std::string &key) {
                const JsonValue &json_value = require(candidate_object, key);
                if (!json_value.is_number()) {
                    throw std::runtime_error(key + " must be an unsigned 64-bit integer");
                }
                const std::string &number_token = json_value.as_number_token();
                std::uint64_t value = 0;
                const auto converted = std::from_chars(number_token.data(),
                                                       number_token.data() + number_token.size(),
                                                       value);
                if (number_token.empty() || converted.ec != std::errc{} ||
                    converted.ptr != number_token.data() + number_token.size()) {
                    throw std::runtime_error(key +
                                             " must be an unsigned 64-bit integer written without "
                                             "a fraction or exponent");
                }
                return value;
            };
            DesignSpaceManifestCandidate candidate;
            candidate.candidate_id = string_field("candidate_id");
            candidate.name = string_field("name");
            candidate.bandwidth_gbps = number_field("bandwidth_gbps");
            candidate.latency_us = number_field("latency_us");
            candidate.oversubscription_factor = number_field("oversubscription_factor");
            candidate.request_count = integer_field("request_count");
            candidate.message_bytes = integer_field("message_bytes");
            candidate.release_interval_ps = integer_field("release_interval_ps");
            candidate.uncertainty_score = number_field("uncertainty_score");
            const JsonValue &tail_risk = require(candidate_object, "tail_risk");
            if (!tail_risk.is_bool()) {
                throw std::runtime_error("tail_risk must be boolean");
            }
            candidate.tail_risk = tail_risk.as_bool();
            candidate.source_id = string_field("source_id");
            if (candidate.request_count > kMaxDesignSpaceManifestTransfers - total_transfer_count) {
                throw std::runtime_error(
                    "candidate request_count exceeds the bounded transfer execution budget");
            }
            total_transfer_count += candidate.request_count;
            const auto promotion = candidate_object.find("promotion_hint");
            if (promotion != candidate_object.end()) {
                if (!promotion->second.is_string() ||
                    promotion->second.as_string().size() >
                        kMaxDesignSpaceManifestIdentityLength) {
                    throw std::runtime_error(
                        "promotion_hint must be a bounded string");
                }
                candidate.promotion_hint = promotion->second.as_string();
            }
            if (candidate.bandwidth_gbps < kMinDesignSpaceBandwidthGbps ||
                candidate.bandwidth_gbps > kMaxDesignSpaceBandwidthGbps ||
                candidate.latency_us < 0.0 ||
                candidate.latency_us > kMaxDesignSpaceLatencyUs ||
                candidate.oversubscription_factor < 1.0 ||
                candidate.oversubscription_factor > kMaxDesignSpaceOversubscription ||
                candidate.request_count == 0 ||
                candidate.message_bytes == 0 || candidate.uncertainty_score < 0.0 ||
                candidate.uncertainty_score > 1.0 ||
                !candidate_ids.insert(candidate.candidate_id).second) {
                throw std::runtime_error(
                    "candidate range or unique candidate_id validation failed");
            }
            const std::map<std::string, std::string> execution_values = {
                {"bandwidth_gbps", canonical_candidate_number(candidate.bandwidth_gbps)},
                {"latency_us", canonical_candidate_number(candidate.latency_us)},
                {"oversubscription_factor",
                 canonical_candidate_number(candidate.oversubscription_factor)},
                {"request_count", std::to_string(candidate.request_count)},
                {"message_bytes", std::to_string(candidate.message_bytes)},
                {"release_interval_ps", std::to_string(candidate.release_interval_ps)},
            };
            if (!candidate_input_digests.insert(candidate_values_digest(execution_values)).second) {
                throw std::runtime_error(
                    "candidate execution inputs must be unique after canonicalization");
            }
            manifest.candidates.push_back(std::move(candidate));
        }
        if (manifest.candidates.empty()) {
            throw std::runtime_error("candidates must contain at least one candidate");
        }
        if (des_promotion_enabled) {
            std::uint64_t bounded_execution_transfer_count = total_transfer_count;
            std::uint64_t top_k_additional_reserve = 0;
            for (const auto &candidate : manifest.candidates) {
                const bool promoted_by_metadata =
                    candidate.uncertainty_score >=
                        kDesignSpaceDesPromotionUncertaintyThreshold ||
                    candidate.tail_risk;
                if (promoted_by_metadata) {
                    if (candidate.request_count >
                        kMaxDesignSpaceManifestTransfers - bounded_execution_transfer_count) {
                        throw std::runtime_error(
                            "candidate manifest exceeds the bounded aggregate Analytical and "
                            "promoted DES transfer execution budget");
                    }
                    bounded_execution_transfer_count += candidate.request_count;
                } else {
                    top_k_additional_reserve =
                        std::max(top_k_additional_reserve, candidate.request_count);
                }
            }
            if (top_k_additional_reserve >
                kMaxDesignSpaceManifestTransfers - bounded_execution_transfer_count) {
                throw std::runtime_error(
                    "candidate manifest exceeds the bounded aggregate Analytical and promoted "
                    "DES transfer execution budget");
            }
        }
    } catch (const std::exception &exception) {
        manifest.validation_error = exception.what();
        manifest.candidates.clear();
    }
    return manifest;
}

std::string candidate_execution_value(const GeneratedCandidate &candidate,
                                      const std::string &name) {
    const auto found = candidate.values.find(name);
    if (found == candidate.values.end()) {
        throw std::invalid_argument("executed S6 candidate is missing " + name);
    }
    return found->second;
}

void append_executed_s6_knob(DesignSpaceCandidateReport &candidate,
                             const std::string &knob_id, const std::string &value_type,
                             const std::string &unit, const std::string &requested_value,
                             const std::string &resolved_value,
                             const std::string &availability = "available") {
    DesignSpaceExecutedS6Knob knob;
    knob.knob_id = knob_id;
    knob.value_type = value_type;
    knob.unit = unit;
    knob.availability = availability;
    knob.requested_value = requested_value;
    knob.resolved_value = resolved_value;
    knob.value = resolved_value;
    candidate.executed_s6_knobs.push_back(std::move(knob));
}

void append_executed_s6_knobs(DesignSpaceCandidateReport &candidate,
                              const CandidateExecutionRecord &execution) {
    const GeneratedCandidate &input = execution.candidate;
    const std::string bandwidth = candidate_execution_value(input, "bandwidth_gbps");
    const std::string oversubscription =
        candidate_execution_value(input, "oversubscription_factor");
    std::string resolved_bandwidth = bandwidth;
    if (execution.promoted_to_des) {
        resolved_bandwidth = canonical_candidate_number(std::stod(bandwidth) /
                                                        std::stod(oversubscription));
    }
    append_executed_s6_knob(candidate, "bandwidth", "real", "Gbit/s", bandwidth,
                            resolved_bandwidth);
    append_executed_s6_knob(candidate, "base_latency", "real", "us",
                            candidate_execution_value(input, "latency_us"),
                            candidate_execution_value(input, "latency_us"));
    append_executed_s6_knob(candidate, "oversubscription", "real", "unitless",
                            oversubscription, oversubscription);
    append_executed_s6_knob(candidate, "queue_factor", "real", "unitless", "0.25",
                            "0.25");
    append_executed_s6_knob(candidate, "congestion_factor", "real", "unitless", "0.10",
                            "0.10");
    append_executed_s6_knob(candidate, "request_count", "uint64", "count",
                            candidate_execution_value(input, "request_count"),
                            candidate_execution_value(input, "request_count"));
    append_executed_s6_knob(candidate, "message_bytes", "uint64", "bytes",
                            candidate_execution_value(input, "message_bytes"),
                            candidate_execution_value(input, "message_bytes"));
    append_executed_s6_knob(candidate, "release_interval", "uint64", "ps",
                            candidate_execution_value(input, "release_interval_ps"),
                            candidate_execution_value(input, "release_interval_ps"));
    append_executed_s6_knob(candidate, "topology_domain_id", "string", "unitless",
                            "candidate-domain", "candidate-domain");
    append_executed_s6_knob(candidate, "topology_domain_kind", "string", "unitless",
                            "scale_up", "scale_up");
    append_executed_s6_knob(candidate, "participant_count", "uint64", "count", "2", "2");
    append_executed_s6_knob(candidate, "module_binding", "string", "unitless",
                            "candidate-execution", "candidate-execution");
    append_executed_s6_knob(candidate, "routing_policy", "string", "unitless", "", "",
                            "not_applicable");
    append_executed_s6_knob(candidate, "collective_algorithm", "string", "unitless", "", "",
                            "not_applicable");
}

void finalize_design_space_contract(DesignSpaceReport &report) {
    report.schema_version = kDesignSpaceReportSchemaVersion;
    report.pareto_front_id = report.report_id + "::pareto-front::s6-p99-throughput";
    report.objective_set_id = "tilesim.s6.p99-throughput.v1";

    std::set<std::string> candidate_ids;
    for (const auto &candidate : report.ranking) {
        if (candidate.candidate_id.empty() || !candidate_ids.insert(candidate.candidate_id).second) {
            throw std::invalid_argument("F7 design-space candidate_id values must be unique");
        }
    }

    for (size_t index = 0; index < report.ranking.size(); ++index) {
        auto &candidate = report.ranking[index];
        const std::string candidate_pointer = "/candidates/" + std::to_string(index);
        const StructuredSubjectRef candidate_subject =
            make_subject("candidate", candidate.candidate_id);
        const StructuredEvidenceRef candidate_ref =
            make_evidence_ref(report.run_id, "design-space", report.schema_version,
                              candidate_pointer, candidate_subject);
        candidate.subject_refs = {candidate_subject};
        candidate.evidence_refs = {candidate_ref};
        candidate.navigation.navigation_scope = "artifact_record";
        candidate.navigation.bridge_run_id.clear();
        candidate.navigation.backend_run_instance_id =
            candidate.promoted_to_des ? candidate.des_run_instance_id
                                      : candidate.analytical_run_instance_id;
        candidate.navigation.parent_run_id = report.run_id;
        candidate.navigation.candidate_id = candidate.candidate_id;
        candidate.navigation.record_ref = candidate_ref;
        candidate.pareto_front_id = report.pareto_front_id;
        candidate.objective_set_id = report.objective_set_id;

        const auto append_objective = [&](const std::string &objective_id,
                                          const std::string &metric_kind,
                                          const std::string &direction, const double value,
                                          const std::string &unit) {
            DesignSpaceObjective objective;
            objective.objective_id = objective_id;
            objective.metric_kind = metric_kind;
            objective.direction = direction;
            objective.value = value;
            objective.unit = unit;
            const std::string stable_objective_id =
                candidate.candidate_id + "::" + objective_id;
            objective.evidence_ref = make_evidence_ref(
                report.run_id, "design-space", report.schema_version,
                candidate_pointer + "/objectives/" +
                    std::to_string(candidate.objectives.size()),
                make_subject("objective", stable_objective_id));
            candidate.objectives.push_back(std::move(objective));
        };
        append_objective("p99_latency", "p99_latency", "minimize",
                         candidate.projected_p99_latency_us, "us");
        append_objective("throughput", "throughput", "maximize",
                         candidate.projected_throughput_requests_per_second,
                         "requests_per_second");

        for (size_t knob_index = 0; knob_index < candidate.executed_s6_knobs.size();
             ++knob_index) {
            auto &knob = candidate.executed_s6_knobs[knob_index];
            const StructuredSubjectRef knob_subject = make_subject(
                "executed_s6_knob", candidate.candidate_id + "::" + knob.knob_id);
            const std::string knob_pointer = candidate_pointer + "/executed_s6_knobs/" +
                                             std::to_string(knob_index);
            knob.source_ref = make_evidence_ref(report.run_id, "design-space",
                                                report.schema_version,
                                                knob_pointer + "/requested_value", knob_subject,
                                                knob.availability);
            knob.evidence_ref = make_evidence_ref(report.run_id, "design-space",
                                                  report.schema_version,
                                                  knob_pointer + "/resolved_value", knob_subject,
                                                  knob.availability);
        }
    }

    const auto complete_objectives = [](const DesignSpaceCandidateReport &candidate) {
        return candidate.objectives.size() == 2 &&
               std::all_of(candidate.objectives.begin(), candidate.objectives.end(),
                           [](const DesignSpaceObjective &objective) {
                               return objective.availability == "available" &&
                                      !objective.unit.empty() &&
                                      (objective.direction == "minimize" ||
                                       objective.direction == "maximize") &&
                                      std::isfinite(objective.value);
                           });
    };
    const auto dominates = [](const DesignSpaceCandidateReport &left,
                              const DesignSpaceCandidateReport &right) {
        bool strictly_better = false;
        for (size_t index = 0; index < left.objectives.size(); ++index) {
            const auto &lhs = left.objectives[index];
            const auto &rhs = right.objectives[index];
            if (lhs.objective_id != rhs.objective_id || lhs.direction != rhs.direction) {
                return false;
            }
            if (lhs.direction == "minimize") {
                if (lhs.value > rhs.value) {
                    return false;
                }
                strictly_better = strictly_better || lhs.value < rhs.value;
            } else {
                if (lhs.value < rhs.value) {
                    return false;
                }
                strictly_better = strictly_better || lhs.value > rhs.value;
            }
        }
        return strictly_better;
    };
    for (size_t left = 0; left < report.ranking.size(); ++left) {
        auto &candidate = report.ranking[left];
        if (!complete_objectives(candidate)) {
            candidate.pareto_membership = "not_evaluated";
            candidate.dominance_status = "insufficient_objectives";
            candidate.dominance_reason_code = "missing_or_invalid_objective";
            continue;
        }
        for (size_t right = 0; right < report.ranking.size(); ++right) {
            if (left == right || !complete_objectives(report.ranking[right])) {
                continue;
            }
            if (dominates(report.ranking[right], candidate)) {
                candidate.dominated_by_candidate_ids.push_back(
                    report.ranking[right].candidate_id);
            }
            if (dominates(candidate, report.ranking[right])) {
                candidate.dominates_candidate_ids.push_back(report.ranking[right].candidate_id);
            }
        }
        std::sort(candidate.dominated_by_candidate_ids.begin(),
                  candidate.dominated_by_candidate_ids.end());
        std::sort(candidate.dominates_candidate_ids.begin(),
                  candidate.dominates_candidate_ids.end());
        if (candidate.dominated_by_candidate_ids.empty()) {
            candidate.pareto_membership = "member";
            candidate.dominance_status = "non_dominated";
            candidate.dominance_reason_code = "no_candidate_strictly_dominates";
        } else {
            candidate.pareto_membership = "not_member";
            candidate.dominance_status = "dominated";
            candidate.dominance_reason_code = "strict_objective_dominance";
        }
    }
}

} // namespace

DesignSpaceReport build_design_space_report(const WindTunnelRunRequest &request,
                                            const WindTunnelRunResult &result,
                                            const MetricsReport &metrics_report,
                                            const ValidationReport &validation_report,
                                            const TailCauseChainReport *tail_cause_chain_report,
                                            const S7HostResult &host_result) {
    DesignSpaceReport report;
    report.run_id = result.summary.run_id;
    report.trace_name =
        result.summary.trace_name.empty() ? metrics_report.trace_name : result.summary.trace_name;
    report.report_id =
        report.trace_name.empty() ? "design-space-report" : report.trace_name + "::design-space";
    report.validation_lane = "synthetic_consistency";
    const bool held_out_validation_complete =
        validation_report.validation_lane == "held_out_real_trace" &&
        validation_report.evidence_tier == "held_out_validation";
    report.evidence_tier = "synthetic_consistency";
    report.claim_scope_summary =
        "S6-only synthetic design-space comparison executes Fabric bandwidth, latency, "
        "oversubscription, workload size, and release timing; S1/S3/S4/S5 knobs are unresolved "
        "and are not claimed as executed.";
    if (validation_report.validation_lane == "held_out_real_trace") {
        report.claim_scope_summary =
            "S6-only candidate runs remain synthetic-consistency evidence. The linked base run "
            "has real-trace validation context, but that evidence is not inherited by candidate "
            "rankings until per-candidate held-out gates are implemented.";
        if (held_out_validation_complete) {
            report.claim_scope_summary +=
                " The base-run held-out gate passed only for its original inputs.";
        }
    }

    report.resolved_fidelity_scope_status = validation_report.resolution_has_not_covered
                                                ? "fail"
                                                : ((validation_report.resolution_has_fallbacks ||
                                                    validation_report.resolution_has_downgrades)
                                                       ? "partial"
                                                       : "pass");
    report.resolved_fidelity_dominant_resolution = validation_report.resolution_dominant_resolution;
    report.resolved_fidelity_dominant_subsystem = validation_report.resolution_dominant_subsystem;

    const std::string requested_fidelity =
        normalize_requested_granularity_tier(request.fidelity_policy);
    const std::string resolved_fidelity =
        result.multi_granularity_profile.des_contract_state == "enforced"
            ? "des"
            : result.multi_granularity_profile.requested_tier;
    const bool des_available = result.multi_granularity_profile.des_contract_state == "enforced";
    const std::string validation_link = "ValidationReport:" + validation_report.report_id;
    const std::string metrics_link = "MetricsReport:" + metrics_report.report_id;
    const std::string tail_link = tail_cause_chain_report != nullptr
                                      ? "TailCauseChainReport:" + tail_cause_chain_report->report_id
                                      : "";
    const std::string envelope_link =
        "S7:execution_envelope:" + host_result.execution_envelope.range_label;

    const auto executable_candidate =
        [&](const std::string &candidate_id, const double bandwidth_gbps, const double latency_us,
            const double oversubscription_factor, const uint64_t request_count,
            const uint64_t message_bytes, const double uncertainty_score, const bool tail_risk,
            const uint64_t release_interval_ps) {
            GeneratedCandidate candidate;
            candidate.candidate_id = candidate_id;
            candidate.values = {
                {"bandwidth_gbps", canonical_candidate_number(bandwidth_gbps)},
                {"latency_us", canonical_candidate_number(latency_us)},
                {"oversubscription_factor",
                 canonical_candidate_number(oversubscription_factor)},
                {"request_count", std::to_string(request_count)},
                {"message_bytes", std::to_string(message_bytes)},
                {"release_interval_ps", std::to_string(release_interval_ps)},
                {"uncertainty_score", canonical_candidate_number(uncertainty_score)},
                {"tail_risk", tail_risk ? "true" : "false"},
            };
            candidate.canonical_digest = candidate_values_digest(candidate.values);
            return candidate;
        };
    const auto apply_execution = [](DesignSpaceCandidateReport &candidate,
                                    const CandidateExecutionRecord &execution) {
        const CandidateRunInstance &resolved =
            execution.promoted_to_des ? execution.des_run : execution.analytical_run;
        candidate.promoted_to_des = execution.promoted_to_des;
        candidate.requested_fidelity = execution.promoted_to_des ? "des" : "analytical";
        candidate.resolved_fidelity = execution.promoted_to_des ? "des" : "analytical";
        candidate.screening_score = execution.analytical_run.p99_latency_us.point;
        candidate.projected_ttft_us = 0.0;
        candidate.projected_tpot_us = 0.0;
        candidate.projected_p95_latency_us = resolved.p95_latency_us.point;
        candidate.projected_p99_latency_us = resolved.p99_latency_us.point;
        candidate.projected_throughput_requests_per_second =
            resolved.throughput_requests_per_second.point;
        candidate.analytical_run_instance_id = execution.analytical_run.run_instance_id;
        candidate.des_run_instance_id =
            execution.promoted_to_des ? execution.des_run.run_instance_id : "";
        candidate.analytical_rank = execution.analytical_rank;
        candidate.final_rank = execution.final_rank;
        candidate.p95_deterministic_lower_us = resolved.p95_latency_us.lower;
        candidate.p95_deterministic_upper_us = resolved.p95_latency_us.upper;
        candidate.p99_deterministic_lower_us = resolved.p99_latency_us.lower;
        candidate.p99_deterministic_upper_us = resolved.p99_latency_us.upper;
        candidate.has_first_state_divergence = execution.has_state_divergence;
        candidate.first_state_divergence_index = execution.first_state_divergence_index;
        candidate.comparison_state_schema = resolved.state_schema;
        candidate.stop_reason = resolved.stop_reason;
        append_executed_s6_knobs(candidate, execution);
    };

    const DesignSpaceCandidateManifest external_manifest =
        load_design_space_candidate_manifest(request.design_space_candidate_manifest_path,
                                             des_available);
    if (!request.design_space_candidate_manifest_path.empty()) {
        report.candidate_source = "external_manifest";
        report.candidate_source_mode = external_manifest.source_mode;
        report.candidate_calibration_level = external_manifest.calibration_level;
        report.candidate_allowed_claim_scope = external_manifest.allowed_claim_scope;
        report.manifest_id = external_manifest.manifest_id;
        report.manifest_path = request.design_space_candidate_manifest_path;
        if (external_manifest.candidates.empty()) {
            report.manifest_validation_status = "fail";
            report.manifest_validation_detail =
                "Design-space candidate manifest " + report.manifest_id +
                " failed closed: " + external_manifest.validation_error;
            report.candidate_count = 0;
            report.promoted_candidate_count = 0;
            return report;
        }
        report.manifest_validation_status = "pass";
        report.manifest_validation_detail = "Design-space candidate manifest loaded " +
                                            std::to_string(external_manifest.candidates.size()) +
                                            " candidate(s).";
        std::vector<GeneratedCandidate> executable_candidates;
        executable_candidates.reserve(external_manifest.candidates.size());
        for (const auto &manifest_candidate : external_manifest.candidates) {
            executable_candidates.push_back(executable_candidate(
                manifest_candidate.candidate_id, manifest_candidate.bandwidth_gbps,
                manifest_candidate.latency_us, manifest_candidate.oversubscription_factor,
                manifest_candidate.request_count, manifest_candidate.message_bytes,
                manifest_candidate.uncertainty_score, manifest_candidate.tail_risk,
                manifest_candidate.release_interval_ps));
        }
        CandidatePromotionPolicy promotion_policy;
        promotion_policy.top_k = des_available ? 1 : 0;
        promotion_policy.uncertainty_threshold =
            des_available ? kDesignSpaceDesPromotionUncertaintyThreshold : 2.0;
        const CandidateExplorationResult executions =
            execute_candidate_exploration(executable_candidates, promotion_policy);
        if (!executions.result.succeeded()) {
            report.manifest_validation_status = "fail";
            report.manifest_validation_detail = executions.result.errors.empty()
                                                    ? "S6 candidate execution failed closed"
                                                    : executions.result.errors.front().code + ": " +
                                                          executions.result.errors.front().message;
            return report;
        }
        for (const auto &manifest_candidate : external_manifest.candidates) {
            DesignSpaceCandidateReport candidate;
            candidate.candidate_id = manifest_candidate.candidate_id;
            candidate.name = manifest_candidate.name;
            candidate.screening_tier = "Analytical";
            const auto execution = std::find_if(
                executions.records.begin(), executions.records.end(), [&](const auto &record) {
                    return record.candidate.candidate_id == manifest_candidate.candidate_id;
                });
            if (execution == executions.records.end()) {
                report.manifest_validation_status = "fail";
                report.manifest_validation_detail =
                    "Candidate execution did not produce a run instance for " +
                    manifest_candidate.candidate_id;
                return report;
            }
            apply_execution(candidate, *execution);
            candidate.promotion_reason = candidate.promoted_to_des
                                             ? execution->promotion_reasons.front()
                                             : "not_promoted_manifest_screening";
            candidate.promotion_hint = manifest_candidate.promotion_hint;
            candidate.runtime_scheduler = "unresolved_not_executed";
            candidate.kv_policy = "unresolved_not_executed";
            candidate.device_profile = "unresolved_not_executed";
            candidate.topology_scale = "fixed_two_endpoint_s6";
            candidate.moe_placement = "unresolved_not_executed";
            candidate.candidate_provenance = manifest_candidate.source_id;
            candidate.validation_lane = report.validation_lane;
            candidate.evidence_tier = report.evidence_tier;
            candidate.claim_scope_summary = report.claim_scope_summary;
            candidate.des_refinement_link =
                candidate.promoted_to_des ? "CandidateRun:" + candidate.des_run_instance_id : "";
            candidate.validation_link = validation_link;
            candidate.metrics_link = metrics_link;
            candidate.tail_attribution_link = tail_link;
            candidate.subsystem_attribution = {
                {"S6", "candidate_run_instance",
                 "Candidate-specific S6 run: " + candidate.analytical_run_instance_id,
                 candidate.projected_p99_latency_us * 1000000.0}};
            report.ranking.push_back(candidate);
        }
        std::sort(report.ranking.begin(), report.ranking.end(),
                  [](const auto &lhs, const auto &rhs) { return lhs.final_rank < rhs.final_rank; });
        report.candidate_count = report.ranking.size();
        report.promoted_candidate_count = static_cast<uint64_t>(std::count_if(
            report.ranking.begin(), report.ranking.end(),
            [](const DesignSpaceCandidateReport &candidate) { return candidate.promoted_to_des; }));
        for (const auto &execution : executions.records) {
            if (!execution.promoted_to_des || execution.analytical_rank == execution.final_rank) {
                continue;
            }
            DesignSpaceDisagreementRecord disagreement;
            disagreement.candidate_id = execution.candidate.candidate_id;
            disagreement.analytical_rank = execution.analytical_rank;
            disagreement.des_rank = execution.final_rank;
            disagreement.detail = "The candidate's own promoted DES run changed its final rank "
                                  "relative to its Analytical run.";
            report.analytical_vs_des_disagreements.push_back(disagreement);
        }
        finalize_design_space_contract(report);
        return report;
    }

    report.manifest_validation_status = "not_applicable";
    report.manifest_validation_detail = "Built-in synthetic design-space candidates are used "
                                        "because no external manifest was requested.";

    DesignSpaceCandidateReport baseline;
    baseline.candidate_id = "candidate_baseline_des_refined";
    baseline.name = "Baseline hosted DES-refined configuration";
    baseline.screening_tier = "Analytical";
    baseline.requested_fidelity = requested_fidelity == "default" ? "des" : requested_fidelity;
    baseline.resolved_fidelity = resolved_fidelity.empty() ? "des" : resolved_fidelity;
    baseline.promoted_to_des = result.multi_granularity_profile.des_contract_state == "enforced";
    baseline.promotion_reason =
        baseline.promoted_to_des ? "tail_risk_or_dynamic_contention" : "not_promoted";
    baseline.screening_score = 0.0;
    baseline.projected_ttft_us = 0.0;
    baseline.projected_tpot_us = 0.0;
    baseline.projected_p95_latency_us = 0.0;
    baseline.projected_p99_latency_us = 0.0;
    baseline.projected_throughput_requests_per_second = 0.0;
    baseline.runtime_scheduler = "unresolved_not_executed";
    baseline.kv_policy = "unresolved_not_executed";
    baseline.device_profile = "unresolved_not_executed";
    baseline.topology_scale = "fixed_two_endpoint_s6";
    baseline.moe_expert_count = 0;
    baseline.moe_placement = "unresolved_not_executed";
    baseline.candidate_provenance = "built_in_synthetic:baseline_des_refined";
    baseline.validation_lane = report.validation_lane;
    baseline.evidence_tier = report.evidence_tier;
    baseline.claim_scope_summary = report.claim_scope_summary;
    baseline.des_refinement_link = baseline.promoted_to_des ? envelope_link : "";
    baseline.validation_link = validation_link;
    baseline.metrics_link = metrics_link;
    baseline.tail_attribution_link = tail_link;
    baseline.subsystem_attribution = {
        {"S6", "fabric_candidate",
         "Only S6 Fabric and workload-injection parameters are executed by this candidate lane.",
         0.0}};

    DesignSpaceCandidateReport prefill = baseline;
    prefill.candidate_id = "candidate_prefill_throttle";
    prefill.name = "S6 release-interval candidate";
    prefill.requested_fidelity = "analytical";
    prefill.resolved_fidelity = "analytical";
    prefill.promoted_to_des = false;
    prefill.promotion_reason = "not_promoted_ranked_below_des_budget";
    prefill.screening_score = 0.0;
    prefill.projected_ttft_us = 0.0;
    prefill.projected_tpot_us = 0.0;
    prefill.projected_p95_latency_us = 0.0;
    prefill.projected_p99_latency_us = 0.0;
    prefill.projected_throughput_requests_per_second = 0.0;
    prefill.runtime_scheduler = "unresolved_not_executed";
    prefill.candidate_provenance = "built_in_synthetic:prefill_throttle";
    prefill.des_refinement_link.clear();
    prefill.subsystem_attribution = {{"S6", "release_interval",
                                      "The candidate executes an S6 workload-injection release "
                                      "interval; no S1 scheduler behavior is claimed.",
                                      0.0}};

    DesignSpaceCandidateReport kv = baseline;
    kv.candidate_id = "candidate_kv_compact";
    kv.name = "S6 bandwidth-latency candidate";
    kv.requested_fidelity = "analytical";
    kv.resolved_fidelity = "analytical";
    kv.promoted_to_des = false;
    kv.promotion_reason = "not_promoted_low_tail_risk";
    kv.screening_score = 0.0;
    kv.projected_ttft_us = 0.0;
    kv.projected_tpot_us = 0.0;
    kv.projected_p95_latency_us = 0.0;
    kv.projected_p99_latency_us = 0.0;
    kv.projected_throughput_requests_per_second = 0.0;
    kv.kv_policy = "unresolved_not_executed";
    kv.candidate_provenance = "built_in_synthetic:kv_compact";
    kv.des_refinement_link.clear();
    kv.subsystem_attribution = {
        {"S6", "fabric_parameters",
         "Only S6 bandwidth and latency differ; S3 KV and S4 device knobs remain unresolved.",
         0.0}};

    constexpr std::uint64_t kBuiltInAnalyticalRunCount = 3;
    const std::uint64_t maximum_des_run_count = des_available ? 1 : 0;
    const std::uint64_t source_request_count =
        std::max<std::uint64_t>(metrics_report.request_count, 8);
    const std::uint64_t built_in_request_count = bounded_uniform_candidate_request_count(
        source_request_count, kBuiltInAnalyticalRunCount, maximum_des_run_count,
        kCandidateExplorationMaxTransfers);
    report.manifest_validation_detail.append(
        " Built-in uniform candidate request_count is deterministically bounded from ");
    report.manifest_validation_detail.append(std::to_string(source_request_count));
    report.manifest_validation_detail.append(" to ");
    report.manifest_validation_detail.append(std::to_string(built_in_request_count));
    report.manifest_validation_detail.append(" using the 100000-transfer aggregate budget across ");
    report.manifest_validation_detail.append(std::to_string(kBuiltInAnalyticalRunCount));
    report.manifest_validation_detail.append(" Analytical run(s) and at most ");
    report.manifest_validation_detail.append(std::to_string(maximum_des_run_count));
    report.manifest_validation_detail.append(" promoted DES run(s).");
    const std::vector<GeneratedCandidate> built_in_candidates = {
        executable_candidate(baseline.candidate_id, 450.0, 0.8, 1.0, built_in_request_count,
                             1048576, des_available ? 0.8 : 0.0, des_available, 100000),
        executable_candidate(prefill.candidate_id, 450.0, 0.8, 1.0, built_in_request_count, 1048576,
                             0.2, false, 5000000),
        executable_candidate(kv.candidate_id, 350.0, 1.2, 1.0, built_in_request_count, 1048576, 0.2,
                             false, 100000),
    };
    CandidatePromotionPolicy built_in_policy;
    built_in_policy.top_k = 0;
    built_in_policy.uncertainty_threshold = des_available ? 0.70 : 2.0;
    const CandidateExplorationResult built_in_execution =
        execute_candidate_exploration(built_in_candidates, built_in_policy);
    if (!built_in_execution.result.succeeded()) {
        throw std::runtime_error(built_in_execution.result.errors.empty()
                                     ? "built-in S6 candidate execution failed closed"
                                     : built_in_execution.result.errors.front().code + ": " +
                                           built_in_execution.result.errors.front().message);
    }
    const auto apply_by_id = [&](DesignSpaceCandidateReport &candidate) {
        const auto execution =
            std::find_if(built_in_execution.records.begin(), built_in_execution.records.end(),
                         [&](const auto &record) {
                             return record.candidate.candidate_id == candidate.candidate_id;
                         });
        if (execution == built_in_execution.records.end()) {
            throw std::runtime_error("candidate execution record missing for " +
                                     candidate.candidate_id);
        }
        apply_execution(candidate, *execution);
        candidate.des_refinement_link =
            candidate.promoted_to_des ? "CandidateRun:" + candidate.des_run_instance_id : "";
        candidate.subsystem_attribution.push_back(
            {"S6", "candidate_run_instance",
             "Candidate-specific S6 metrics were produced by " +
                 candidate.analytical_run_instance_id,
             candidate.projected_p99_latency_us * 1000000.0});
    };
    apply_by_id(baseline);
    apply_by_id(prefill);
    apply_by_id(kv);
    baseline.promotion_reason =
        baseline.promoted_to_des ? "tail_risk_or_dynamic_contention" : "not_promoted";
    prefill.promotion_reason = "not_promoted_ranked_below_des_budget";
    kv.promotion_reason = "not_promoted_low_tail_risk";

    report.ranking = {baseline, prefill, kv};
    std::sort(report.ranking.begin(), report.ranking.end(),
              [](const auto &lhs, const auto &rhs) { return lhs.final_rank < rhs.final_rank; });
    report.candidate_count = report.ranking.size();
    report.promoted_candidate_count = static_cast<uint64_t>(std::count_if(
        report.ranking.begin(), report.ranking.end(),
        [](const DesignSpaceCandidateReport &candidate) { return candidate.promoted_to_des; }));

    for (const auto &execution : built_in_execution.records) {
        if (!execution.promoted_to_des || execution.analytical_rank == execution.final_rank) {
            continue;
        }
        DesignSpaceDisagreementRecord disagreement;
        disagreement.candidate_id = execution.candidate.candidate_id;
        disagreement.analytical_rank = execution.analytical_rank;
        disagreement.des_rank = execution.final_rank;
        disagreement.detail = "The candidate's own promoted DES run changed its final rank "
                              "relative to its Analytical run.";
        report.analytical_vs_des_disagreements.push_back(disagreement);
    }

    finalize_design_space_contract(report);
    return report;
}

} // namespace wind_tunnel


std::string to_json(const DesignSpaceReport &report) {
    std::ostringstream out;
    const auto append_string_array = [&out](const std::vector<std::string> &values) {
        out << "[";
        for (size_t index = 0; index < values.size(); ++index) {
            if (index > 0) {
                out << ",";
            }
            out << "\"" << escape_json_string(values[index]) << "\"";
        }
        out << "]";
    };
    const auto append_subject_refs = [&out](const std::vector<StructuredSubjectRef> &refs) {
        out << "[";
        for (size_t index = 0; index < refs.size(); ++index) {
            if (index > 0) {
                out << ",";
            }
            out << TileSim::Core::to_json(refs[index]);
        }
        out << "]";
    };
    const auto append_evidence_refs = [&out](const std::vector<StructuredEvidenceRef> &refs) {
        out << "[";
        for (size_t index = 0; index < refs.size(); ++index) {
            if (index > 0) {
                out << ",";
            }
            out << TileSim::Core::to_json(refs[index]);
        }
        out << "]";
    };
    const auto append_knob_value = [&out](const DesignSpaceExecutedS6Knob &knob,
                                          const std::string &value) {
        if (knob.availability != "available") {
            out << "null";
        } else if (knob.value_type == "uint64" || knob.value_type == "real") {
            out << value;
        } else {
            out << "\"" << escape_json_string(value) << "\"";
        }
    };
    out << "{" << "\"report_kind\":\"design_space_report\","
        << "\"schema_version\":\"" << escape_json_string(report.schema_version) << "\","
        << "\"contract_version\":\"" << escape_json_string(report.schema_version) << "\","
        << "\"run_id\":\"" << escape_json_string(report.run_id) << "\","
        << "\"report_id\":\""
        << escape_json_string(report.report_id) << "\"," << "\"trace_name\":\""
        << escape_json_string(report.trace_name) << "\"," << "\"host_path\":\""
        << escape_json_string(report.host_path) << "\"," << "\"screening_tier\":\""
        << escape_json_string(report.screening_tier) << "\"," << "\"design_space_lane\":\""
        << escape_json_string(report.design_space_lane) << "\"," << "\"execution_scope\":\""
        << escape_json_string(report.execution_scope) << "\"," << "\"candidate_source\":\""
        << escape_json_string(report.candidate_source) << "\"," << "\"candidate_source_mode\":\""
        << escape_json_string(report.candidate_source_mode) << "\","
        << "\"candidate_calibration_level\":\""
        << escape_json_string(report.candidate_calibration_level) << "\","
        << "\"candidate_allowed_claim_scope\":\""
        << escape_json_string(report.candidate_allowed_claim_scope) << "\"," << "\"manifest_id\":\""
        << escape_json_string(report.manifest_id) << "\"," << "\"manifest_path\":\""
        << escape_json_string(report.manifest_path) << "\"," << "\"manifest_validation_status\":\""
        << escape_json_string(report.manifest_validation_status) << "\","
        << "\"manifest_validation_detail\":\""
        << escape_json_string(report.manifest_validation_detail) << "\","
        << "\"validation_lane\":\"" << escape_json_string(report.validation_lane) << "\","
        << "\"evidence_tier\":\"" << escape_json_string(report.evidence_tier) << "\","
        << "\"claim_scope_summary\":\"" << escape_json_string(report.claim_scope_summary) << "\","
        << "\"resolved_fidelity_scope_status\":\""
        << escape_json_string(report.resolved_fidelity_scope_status) << "\","
        << "\"resolved_fidelity_dominant_resolution\":\""
        << escape_json_string(report.resolved_fidelity_dominant_resolution) << "\","
        << "\"resolved_fidelity_dominant_subsystem\":\""
        << escape_json_string(report.resolved_fidelity_dominant_subsystem) << "\","
        << "\"candidate_count\":" << report.candidate_count << ","
        << "\"promoted_candidate_count\":" << report.promoted_candidate_count << ","
        << "\"provenance\":{"
        << "\"source_mode\":\"" << escape_json_string(report.candidate_source_mode) << "\","
        << "\"calibration_level\":\""
        << escape_json_string(report.candidate_calibration_level) << "\","
        << "\"allowed_claim_scope\":\""
        << escape_json_string(report.candidate_allowed_claim_scope) << "\"},"
        << "\"pareto_front_id\":\"" << escape_json_string(report.pareto_front_id) << "\","
        << "\"objective_set_id\":\"" << escape_json_string(report.objective_set_id) << "\","
        << "\"candidates\":[";
    for (size_t i = 0; i < report.ranking.size(); ++i) {
        const auto &candidate = report.ranking[i];
        if (i > 0) {
            out << ",";
        }
        out << "{" << "\"candidate_id\":\"" << escape_json_string(candidate.candidate_id) << "\","
            << "\"name\":\"" << escape_json_string(candidate.name) << "\","
            << "\"screening_tier\":\"" << escape_json_string(candidate.screening_tier) << "\","
            << "\"requested_fidelity\":\"" << escape_json_string(candidate.requested_fidelity)
            << "\"," << "\"resolved_fidelity\":\""
            << escape_json_string(candidate.resolved_fidelity) << "\","
            << "\"promoted_to_des\":" << (candidate.promoted_to_des ? "true" : "false") << ","
            << "\"promotion_reason\":\"" << escape_json_string(candidate.promotion_reason) << "\","
            << "\"promotion_hint\":\"" << escape_json_string(candidate.promotion_hint) << "\","
            << "\"screening_score\":" << candidate.screening_score << ","
            << "\"projected_ttft_us\":" << candidate.projected_ttft_us << ","
            << "\"projected_tpot_us\":" << candidate.projected_tpot_us << ","
            << "\"projected_p95_latency_us\":" << candidate.projected_p95_latency_us << ","
            << "\"projected_p99_latency_us\":" << candidate.projected_p99_latency_us << ","
            << "\"projected_throughput_requests_per_second\":"
            << candidate.projected_throughput_requests_per_second << "," << "\"metric_source\":\""
            << escape_json_string(candidate.metric_source) << "\","
            << "\"analytical_run_instance_id\":\""
            << escape_json_string(candidate.analytical_run_instance_id) << "\","
            << "\"des_run_instance_id\":\"" << escape_json_string(candidate.des_run_instance_id)
            << "\"," << "\"metric_availability\":{"
            << "\"ttft\":" << (candidate.ttft_available ? "true" : "false") << ","
            << "\"tpot\":" << (candidate.tpot_available ? "true" : "false") << "},"
            << "\"analytical_rank\":" << candidate.analytical_rank << ","
            << "\"final_rank\":" << candidate.final_rank << "," << "\"deterministic_bounds_us\":{"
            << "\"method\":\"single_deterministic_run\","
            << "\"p95\":{\"lower\":" << candidate.p95_deterministic_lower_us
            << ",\"upper\":" << candidate.p95_deterministic_upper_us << "},"
            << "\"p99\":{\"lower\":" << candidate.p99_deterministic_lower_us
            << ",\"upper\":" << candidate.p99_deterministic_upper_us << "}},"
            << "\"first_state_divergence\":{\"present\":"
            << (candidate.has_first_state_divergence ? "true" : "false")
            << ",\"index\":" << candidate.first_state_divergence_index << ",\"state_schema\":\""
            << escape_json_string(candidate.comparison_state_schema) << "\"},"
            << "\"stop_reason\":\"" << escape_json_string(candidate.stop_reason) << "\","
            << "\"candidate_knobs\":{" << "\"runtime_scheduler\":\""
            << escape_json_string(candidate.runtime_scheduler) << "\"," << "\"kv_policy\":\""
            << escape_json_string(candidate.kv_policy) << "\"," << "\"device_profile\":\""
            << escape_json_string(candidate.device_profile) << "\"," << "\"topology_scale\":\""
            << escape_json_string(candidate.topology_scale) << "\","
            << "\"moe_expert_count\":" << candidate.moe_expert_count << ","
            << "\"moe_placement\":\"" << escape_json_string(candidate.moe_placement) << "\"},"
            << "\"runtime_scheduler\":\"" << escape_json_string(candidate.runtime_scheduler)
            << "\"," << "\"kv_policy\":\"" << escape_json_string(candidate.kv_policy) << "\","
            << "\"device_profile\":\"" << escape_json_string(candidate.device_profile) << "\","
            << "\"topology_scale\":\"" << escape_json_string(candidate.topology_scale) << "\","
            << "\"moe_expert_count\":" << candidate.moe_expert_count << ","
            << "\"moe_placement\":\"" << escape_json_string(candidate.moe_placement) << "\","
            << "\"candidate_provenance\":\"" << escape_json_string(candidate.candidate_provenance)
            << "\"," << "\"validation_lane\":\"" << escape_json_string(candidate.validation_lane)
            << "\"," << "\"evidence_tier\":\"" << escape_json_string(candidate.evidence_tier)
            << "\"," << "\"claim_scope_summary\":\""
            << escape_json_string(candidate.claim_scope_summary) << "\","
            << "\"des_refinement_link\":\"" << escape_json_string(candidate.des_refinement_link)
            << "\"," << "\"validation_link\":\"" << escape_json_string(candidate.validation_link)
            << "\"," << "\"metrics_link\":\"" << escape_json_string(candidate.metrics_link) << "\","
            << "\"tail_attribution_link\":\"" << escape_json_string(candidate.tail_attribution_link)
            << "\"," << "\"subject_refs\":";
        append_subject_refs(candidate.subject_refs);
        out << ",\"evidence_refs\":";
        append_evidence_refs(candidate.evidence_refs);
        out << ",\"navigation\":{"
            << "\"navigation_scope\":\""
            << escape_json_string(candidate.navigation.navigation_scope) << "\","
            << "\"bridge_run_id\":";
        if (candidate.navigation.bridge_run_id.empty()) {
            out << "null";
        } else {
            out << "\"" << escape_json_string(candidate.navigation.bridge_run_id) << "\"";
        }
        out << ",\"backend_run_instance_id\":\""
            << escape_json_string(candidate.navigation.backend_run_instance_id) << "\","
            << "\"parent_run_id\":\"" << escape_json_string(candidate.navigation.parent_run_id)
            << "\",\"candidate_id\":\"" << escape_json_string(candidate.navigation.candidate_id)
            << "\",\"record_ref\":" << TileSim::Core::to_json(candidate.navigation.record_ref)
            << "},\"pareto_front_id\":\"" << escape_json_string(candidate.pareto_front_id)
            << "\",\"objective_set_id\":\"" << escape_json_string(candidate.objective_set_id)
            << "\",\"pareto_member\":";
        if (candidate.pareto_membership == "member") {
            out << "true";
        } else if (candidate.pareto_membership == "not_member") {
            out << "false";
        } else {
            out << "null";
        }
        out << ",\"dominated_by_candidate_ids\":";
        append_string_array(candidate.dominated_by_candidate_ids);
        out << ",\"dominates_candidate_ids\":";
        append_string_array(candidate.dominates_candidate_ids);
        out << ",\"dominance_status\":\"" << escape_json_string(candidate.dominance_status)
            << "\",\"dominance_reason_code\":\""
            << escape_json_string(candidate.dominance_reason_code) << "\",\"objectives\":[";
        for (size_t objective_index = 0; objective_index < candidate.objectives.size();
             ++objective_index) {
            const auto &objective = candidate.objectives[objective_index];
            if (objective_index > 0) {
                out << ",";
            }
            out << "{\"objective_id\":\"" << escape_json_string(objective.objective_id)
                << "\",\"metric_kind\":\"" << escape_json_string(objective.metric_kind)
                << "\",\"direction\":\"" << escape_json_string(objective.direction)
                << "\",\"value\":" << objective.value << ",\"unit\":\""
                << escape_json_string(objective.unit) << "\",\"availability\":\""
                << escape_json_string(objective.availability) << "\",\"evidence_ref\":"
                << TileSim::Core::to_json(objective.evidence_ref) << "}";
        }
        out << "],\"executed_s6_knobs\":[";
        for (size_t knob_index = 0; knob_index < candidate.executed_s6_knobs.size();
             ++knob_index) {
            const auto &knob = candidate.executed_s6_knobs[knob_index];
            if (knob_index > 0) {
                out << ",";
            }
            out << "{\"knob_id\":\"" << escape_json_string(knob.knob_id)
                << "\",\"subsystem\":\"" << escape_json_string(knob.subsystem)
                << "\",\"value_type\":\"" << escape_json_string(knob.value_type)
                << "\",\"value\":";
            append_knob_value(knob, knob.value);
            out << ",\"unit\":\"" << escape_json_string(knob.unit)
                << "\",\"availability\":\"" << escape_json_string(knob.availability)
                << "\",\"requested_value\":";
            append_knob_value(knob, knob.requested_value);
            out << ",\"resolved_value\":";
            append_knob_value(knob, knob.resolved_value);
            out << ",\"source_ref\":" << TileSim::Core::to_json(knob.source_ref)
                << ",\"evidence_ref\":" << TileSim::Core::to_json(knob.evidence_ref) << "}";
        }
        out << "],\"subsystem_attribution\":[";
        for (size_t j = 0; j < candidate.subsystem_attribution.size(); ++j) {
            const auto &attribution = candidate.subsystem_attribution[j];
            if (j > 0) {
                out << ",";
            }
            out << "{" << "\"subsystem\":\"" << escape_json_string(attribution.subsystem) << "\","
                << "\"reason\":\"" << escape_json_string(attribution.reason) << "\","
                << "\"detail\":\"" << escape_json_string(attribution.detail) << "\","
                << "\"score_ps\":" << attribution.score_ps << "}";
        }
        out << "]}";
    }
    out << "]";
    const std::string serialized_candidates = out.str();
    const std::string candidates_marker = "\"candidates\":";
    const size_t candidates_offset = serialized_candidates.rfind(candidates_marker);
    if (candidates_offset == std::string::npos) {
        throw std::logic_error("design-space candidate serialization marker is missing");
    }
    out << ",\"ranking\":"
        << serialized_candidates.substr(candidates_offset + candidates_marker.size())
        << ",\"analytical_vs_des_disagreements\":[";
    for (size_t i = 0; i < report.analytical_vs_des_disagreements.size(); ++i) {
        const auto &disagreement = report.analytical_vs_des_disagreements[i];
        if (i > 0) {
            out << ",";
        }
        out << "{" << "\"candidate_id\":\"" << escape_json_string(disagreement.candidate_id)
            << "\"," << "\"analytical_rank\":" << disagreement.analytical_rank << ","
            << "\"des_rank\":" << disagreement.des_rank << "," << "\"detail\":\""
            << escape_json_string(disagreement.detail) << "\"" << "}";
    }
    out << "]}";
    return out.str();
}

} // namespace TileSim::Core
