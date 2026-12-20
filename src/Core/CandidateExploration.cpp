#include "Core/CandidateExploration.h"

#include "S6_Fabric/FlowDesFabricModule.h"
#include "S6_Fabric/ModularFabric.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <iomanip>
#include <limits>
#include <locale>
#include <memory>
#include <set>
#include <sstream>
#include <stdexcept>

namespace TileSim {
namespace Core {

namespace {

constexpr double kMinCandidateBandwidthGbps = 0.000001;
constexpr double kMaxCandidateBandwidthGbps = 100000.0;
constexpr double kMaxCandidateLatencyUs = 1000000.0;
constexpr double kMaxCandidateOversubscription = 1000000.0;

bool parse_number(const std::string &text, double &value) {
    try {
        std::size_t consumed = 0;
        value = std::stod(text, &consumed);
        return consumed == text.size() && std::isfinite(value);
    } catch (...) {
        return false;
    }
}

bool valid_value(const CandidateVariable &variable, const std::string &value) {
    if (variable.type == CandidateVariableType::Enumeration) {
        return !value.empty();
    }
    if (variable.type == CandidateVariableType::Boolean) {
        return value == "true" || value == "false";
    }
    double number = 0.0;
    if (!parse_number(value, number)) {
        return false;
    }
    return variable.type != CandidateVariableType::Integer || std::floor(number) == number;
}

std::string canonical_values(const std::map<std::string, std::string> &values) {
    std::ostringstream output;
    for (const auto &[name, value] : values) {
        output << name << '=' << value << ';';
    }
    return output.str();
}

std::string stable_digest(const std::string &text) {
    std::uint64_t hash = 1469598103934665603ULL;
    for (const unsigned char value : text) {
        hash ^= value;
        hash *= 1099511628211ULL;
    }
    std::ostringstream output;
    output << std::hex << hash;
    return output.str();
}

bool constraint_satisfied(const CandidateConstraint &constraint,
                          const std::map<std::string, std::string> &values) {
    const auto left = values.find(constraint.left_variable);
    if (left == values.end()) {
        return false;
    }
    std::string right = constraint.right_operand;
    if (constraint.right_operand_is_variable) {
        const auto found = values.find(constraint.right_operand);
        if (found == values.end()) {
            return false;
        }
        right = found->second;
    }
    if (constraint.relation == CandidateConstraintRelation::Equal) {
        return left->second == right;
    }
    if (constraint.relation == CandidateConstraintRelation::NotEqual) {
        return left->second != right;
    }
    double left_number = 0.0;
    double right_number = 0.0;
    if (!parse_number(left->second, left_number) || !parse_number(right, right_number)) {
        return false;
    }
    return constraint.relation == CandidateConstraintRelation::LessEqual
               ? left_number <= right_number
               : left_number >= right_number;
}

std::string derive(const CandidateDerivedVariable &derived,
                   const std::map<std::string, std::string> &values) {
    const auto left = values.find(derived.left_variable);
    if (left == values.end()) {
        throw std::invalid_argument("derived variable references missing left operand");
    }
    if (derived.operation == CandidateDerivedOperation::Copy) {
        return left->second;
    }
    const auto right = values.find(derived.right_variable);
    if (right == values.end()) {
        throw std::invalid_argument("derived variable references missing right operand");
    }
    if (derived.operation == CandidateDerivedOperation::Concatenate) {
        return left->second + ":" + right->second;
    }
    double left_number = 0.0;
    double right_number = 0.0;
    if (!parse_number(left->second, left_number) || !parse_number(right->second, right_number)) {
        throw std::invalid_argument("numeric derived variable has nonnumeric operand");
    }
    std::ostringstream output;
    output << std::setprecision(12)
           << (derived.operation == CandidateDerivedOperation::Product
                   ? left_number * right_number
                   : left_number + right_number);
    return output.str();
}

double candidate_number(const GeneratedCandidate &candidate, const std::string &name,
                        const double fallback) {
    const auto found = candidate.values.find(name);
    if (found == candidate.values.end()) {
        return fallback;
    }
    double value = fallback;
    if (!parse_number(found->second, value)) {
        throw std::invalid_argument("candidate field '" + name + "' is not a finite number");
    }
    return value;
}

std::uint64_t candidate_unsigned_integer(const GeneratedCandidate &candidate,
                                         const std::string &name,
                                         const std::uint64_t fallback) {
    const auto found = candidate.values.find(name);
    if (found == candidate.values.end()) {
        return fallback;
    }
    std::uint64_t value = 0;
    const auto converted =
        std::from_chars(found->second.data(), found->second.data() + found->second.size(), value);
    if (found->second.empty() || converted.ec != std::errc{} ||
        converted.ptr != found->second.data() + found->second.size()) {
        throw std::invalid_argument("candidate field '" + name +
                                    "' is not an unsigned 64-bit integer");
    }
    return value;
}

bool candidate_boolean(const GeneratedCandidate &candidate, const std::string &name,
                       const bool fallback) {
    const auto found = candidate.values.find(name);
    if (found == candidate.values.end()) {
        return fallback;
    }
    if (found->second != "true" && found->second != "false") {
        throw std::invalid_argument("candidate field '" + name + "' is not boolean");
    }
    return found->second == "true";
}

std::map<std::string, std::string>
normalized_candidate_execution_values(const GeneratedCandidate &candidate) {
    return {
        {"bandwidth_gbps",
         canonical_candidate_number(candidate_number(candidate, "bandwidth_gbps", 400.0))},
        {"latency_us",
         canonical_candidate_number(candidate_number(candidate, "latency_us", 1.0))},
        {"oversubscription_factor",
         canonical_candidate_number(
             candidate_number(candidate, "oversubscription_factor", 1.0))},
        {"request_count",
         std::to_string(candidate_unsigned_integer(candidate, "request_count", 8))},
        {"message_bytes",
         std::to_string(candidate_unsigned_integer(candidate, "message_bytes", 1048576))},
        {"release_interval_ps",
         std::to_string(
             candidate_unsigned_integer(candidate, "release_interval_ps", 100000))},
    };
}

CandidateRunInstance run_candidate(const GeneratedCandidate &candidate,
                                   const FidelityTier fidelity) {
    const std::uint64_t request_count_value =
        candidate_unsigned_integer(candidate, "request_count", 8);
    const std::uint64_t message_bytes_value =
        candidate_unsigned_integer(candidate, "message_bytes", 1048576);
    const double bandwidth = candidate_number(candidate, "bandwidth_gbps", 400.0);
    const double latency = candidate_number(candidate, "latency_us", 1.0);
    const double oversubscription = candidate_number(candidate, "oversubscription_factor", 1.0);
    const std::uint64_t release_interval_value =
        candidate_unsigned_integer(candidate, "release_interval_ps", 100000);
    const bool release_time_overflows =
        request_count_value > 1 && release_interval_value != 0 &&
        request_count_value - 1 >
            std::numeric_limits<std::uint64_t>::max() / release_interval_value;
    if (request_count_value == 0 || message_bytes_value == 0 ||
        request_count_value > std::numeric_limits<std::size_t>::max() ||
        message_bytes_value > std::numeric_limits<std::size_t>::max() ||
        bandwidth < kMinCandidateBandwidthGbps || bandwidth > kMaxCandidateBandwidthGbps ||
        latency < 0.0 || latency > kMaxCandidateLatencyUs || oversubscription < 1.0 ||
        oversubscription > kMaxCandidateOversubscription || release_time_overflows) {
        throw std::invalid_argument(
            "candidate execution fields violate request, byte, timing, or Fabric bounds");
    }
    const long double serialization_time_ps =
        static_cast<long double>(message_bytes_value) * 8000.0L *
        static_cast<long double>(oversubscription) / static_cast<long double>(bandwidth);
    const long double service_time_ps =
        static_cast<long double>(latency) * 1000000.0L +
        std::max(1.0L, std::ceil(serialization_time_ps));
    const long double last_release_time_ps =
        static_cast<long double>(request_count_value - 1) *
        static_cast<long double>(release_interval_value);
    const long double conservative_finish_time_ps =
        last_release_time_ps + static_cast<long double>(request_count_value) *
                                   service_time_ps * 1.35L;
    if (!std::isfinite(conservative_finish_time_ps) ||
        conservative_finish_time_ps >
            static_cast<long double>(std::numeric_limits<std::uint64_t>::max())) {
        throw std::invalid_argument(
            "candidate timing combination exceeds the representable S6 simulation timeline");
    }
    const std::size_t request_count = static_cast<std::size_t>(request_count_value);
    const std::size_t message_bytes = static_cast<std::size_t>(message_bytes_value);
    const std::uint64_t release_interval_ps = release_interval_value;

    Fabric::DomainSpec domain;
    domain.domain_id = "candidate-domain";
    domain.member_devices = {"gpu0", "gpu1"};
    domain.domain_type = Fabric::FabricDomainKind::ScaleUp;
    Fabric::ModuleBindingSpec binding;
    binding.module_name = "candidate-execution";
    binding.module_kind = Fabric::FabricDomainKind::ScaleUp;
    const double effective_des_bandwidth = bandwidth / oversubscription;
    binding.override_params = {{"bandwidth_gbps", canonical_candidate_number(bandwidth)},
                               {"latency_us", canonical_candidate_number(latency)},
                               {"oversubscription_factor",
                                canonical_candidate_number(oversubscription)},
                               {"queue_factor", "0.25"},
                               {"congestion_factor", "0.10"}};
    Fabric::TopologySpec topology;
    topology.devices = {{"gpu0", "GPU", "candidate"}, {"gpu1", "GPU", "candidate"}};
    topology.links = {{"gpu0", "gpu1", domain.domain_id, effective_des_bandwidth, latency}};
    std::unique_ptr<Fabric::IFabricModule> module;
    if (fidelity == FidelityTier::DES) {
        binding.override_params["bandwidth_gbps"] =
            canonical_candidate_number(effective_des_bandwidth);
        module = std::make_unique<Fabric::FlowDesFabricModule>("candidate-execution",
                                                               Fabric::FabricDomainKind::ScaleUp);
    } else {
        module = std::make_unique<Fabric::GenericFabricModule>("candidate-execution",
                                                               Fabric::FabricDomainKind::ScaleUp,
                                                               Fabric::FidelityLevel::Analytical);
    }
    module->load_domain_spec(domain, binding, topology);
    std::string reason;
    if (!module->validate_domain_spec(reason)) {
        throw std::runtime_error(reason);
    }

    const std::string execution_input_digest =
        candidate_values_digest(normalized_candidate_execution_values(candidate));
    CandidateRunInstance run;
    run.candidate_id = candidate.candidate_id;
    run.fidelity = fidelity;
    run.input_digest = execution_input_digest;
    run.run_instance_id =
        candidate.candidate_id + "::" + to_string(fidelity) + "::" + execution_input_digest;
    std::vector<double> latencies;
    double final_finish_us = 0.0;
    for (std::size_t index = 0; index < request_count; ++index) {
        Fabric::TransferRequest transfer;
        transfer.request_id = candidate.candidate_id + "::request" + std::to_string(index);
        transfer.phase_id = transfer.request_id + "::phase";
        transfer.message_bytes = message_bytes;
        transfer.participant_count = 2;
        transfer.src_endpoints = {"gpu0"};
        transfer.dst_endpoints = {"gpu1"};
        const Fabric::SimTime release_time = index * release_interval_ps;
        const auto result = module->execute_transfer(transfer, {release_time, transfer.request_id});
        if (Fabric::is_fatal_transfer_failure(result.fallback_reason)) {
            throw std::runtime_error("candidate Fabric execution failed closed: " +
                                     result.fallback_reason);
        }
        if (result.start_time_ps < release_time || result.finish_time_ps < result.start_time_ps) {
            throw std::runtime_error(
                "candidate Fabric execution produced a non-monotonic timeline");
        }
        const double latency_us = static_cast<double>(result.finish_time_ps - release_time) / 1e6;
        latencies.push_back(latency_us);
        final_finish_us =
            std::max(final_finish_us, static_cast<double>(result.finish_time_ps) / 1e6);
        std::ostringstream common_state;
        common_state << run.state_schema << ":request=" << index
                     << ":release_time_ps=" << release_time
                     << ":start_time_ps=" << result.start_time_ps
                     << ":finish_time_ps=" << result.finish_time_ps
                     << ":queue_delay_ps=" << result.queue_delay_ps
                     << ":serialization_delay_ps=" << result.serialization_delay_ps
                     << ":congestion_delay_ps=" << result.congestion_delay_ps
                     << ":message_bytes=" << message_bytes;
        run.state_digests.push_back(stable_digest(common_state.str()));
    }
    std::sort(latencies.begin(), latencies.end());
    const auto percentile = [&](const double fraction) {
        const std::size_t index =
            static_cast<std::size_t>(std::ceil(fraction * static_cast<double>(latencies.size()))) -
            1;
        return latencies[std::min(index, latencies.size() - 1)];
    };
    const double p95 = percentile(0.95);
    const double p99 = percentile(0.99);
    const double throughput =
        final_finish_us == 0.0 ? 0.0 : static_cast<double>(request_count) * 1e6 / final_finish_us;
    run.p95_latency_us = {p95, p95, p95};
    run.p99_latency_us = {p99, p99, p99};
    run.throughput_requests_per_second = {throughput, throughput, throughput};
    run.stop_reason = "candidate_requests_completed";
    return run;
}

} // namespace

std::string candidate_values_digest(const std::map<std::string, std::string> &values) {
    return stable_digest(canonical_values(values));
}

std::string canonical_candidate_number(double value) {
    if (!std::isfinite(value)) {
        throw std::invalid_argument("candidate numeric value must be finite");
    }
    if (value == 0.0) {
        value = 0.0;
    }
    std::ostringstream output;
    output.imbue(std::locale::classic());
    output << std::setprecision(std::numeric_limits<double>::max_digits10) << value;
    return output.str();
}

std::uint64_t bounded_uniform_candidate_request_count(const std::uint64_t requested_request_count,
                                                      const std::uint64_t analytical_run_count,
                                                      const std::uint64_t maximum_des_run_count,
                                                      const std::uint64_t max_execution_transfers) {
    if (requested_request_count == 0 || analytical_run_count == 0 ||
        maximum_des_run_count > analytical_run_count || max_execution_transfers == 0 ||
        analytical_run_count > std::numeric_limits<std::uint64_t>::max() - maximum_des_run_count) {
        throw std::invalid_argument("uniform candidate execution budget inputs are invalid");
    }
    const std::uint64_t maximum_run_count = analytical_run_count + maximum_des_run_count;
    const std::uint64_t request_count_cap = max_execution_transfers / maximum_run_count;
    if (request_count_cap == 0) {
        throw std::invalid_argument(
            "uniform candidate execution budget cannot fund one request per run");
    }
    return std::min(requested_request_count, request_count_cap);
}

CandidateRunInstance replay_s6_candidate_run(const GeneratedCandidate &candidate,
                                             const FidelityTier fidelity) {
    return run_candidate(candidate, fidelity);
}

CandidateGenerationResult generate_candidates(const CandidateSpaceSpecification &specification) {
    CandidateGenerationResult generated;
    generated.result = contract_success();
    if (specification.schema_version != kCandidateSpaceSchemaVersion ||
        specification.space_id.empty() || specification.variables.empty() ||
        specification.generation_budget == 0) {
        generated.result = contract_fail_closed(
            ErrorCategory::InvalidInput, "CANDIDATE_SPACE_INVALID",
            "candidate space requires schema, identity, variables, and nonzero budget",
            "candidate_space");
        return generated;
    }
    std::set<std::string> variable_names;
    std::map<std::string, CandidateVariableType> variable_types;
    for (const auto &variable : specification.variables) {
        if (variable.name.empty() || variable.values.empty() ||
            !variable_names.insert(variable.name).second ||
            !std::all_of(variable.values.begin(), variable.values.end(),
                         [&](const auto &value) { return valid_value(variable, value); })) {
            generated.result = contract_fail_closed(
                ErrorCategory::InvalidInput, "CANDIDATE_VARIABLE_INVALID",
                "candidate variables require unique names and type-correct values", "variables");
            return generated;
        }
        variable_types.emplace(variable.name, variable.type);
    }
    for (const auto &constraint : specification.hard_constraints) {
        const auto left = variable_types.find(constraint.left_variable);
        const auto right = constraint.right_operand_is_variable
                               ? variable_types.find(constraint.right_operand)
                               : variable_types.end();
        const bool ordered_relation =
            constraint.relation == CandidateConstraintRelation::LessEqual ||
            constraint.relation == CandidateConstraintRelation::GreaterEqual;
        const auto numeric_type = [](const CandidateVariableType type) {
            return type == CandidateVariableType::Integer || type == CandidateVariableType::Real;
        };
        double literal = 0.0;
        if (left == variable_types.end() ||
            (constraint.right_operand_is_variable && right == variable_types.end()) ||
            (!constraint.right_operand_is_variable && constraint.right_operand.empty()) ||
            (ordered_relation && (!numeric_type(left->second) ||
                                  (constraint.right_operand_is_variable
                                       ? !numeric_type(right->second)
                                       : !parse_number(constraint.right_operand, literal))))) {
            generated.result = contract_fail_closed(
                ErrorCategory::InvalidInput, "CANDIDATE_CONSTRAINT_INVALID",
                "hard constraints must reference declared variables and use numeric operands for "
                "ordered relations",
                "hard_constraints");
            return generated;
        }
    }
    std::set<std::string> derived_names;
    for (const auto &derived : specification.derived_variables) {
        const auto left = variable_types.find(derived.left_variable);
        const auto right = variable_types.find(derived.right_variable);
        const bool needs_right = derived.operation != CandidateDerivedOperation::Copy;
        const bool numeric_operation = derived.operation == CandidateDerivedOperation::Product ||
                                       derived.operation == CandidateDerivedOperation::Sum;
        const auto numeric_type = [](const CandidateVariableType type) {
            return type == CandidateVariableType::Integer || type == CandidateVariableType::Real;
        };
        if (derived.name.empty() || variable_names.count(derived.name) != 0 ||
            !derived_names.insert(derived.name).second || left == variable_types.end() ||
            (needs_right && right == variable_types.end()) ||
            (numeric_operation && (!numeric_type(left->second) || !numeric_type(right->second)))) {
            generated.result = contract_fail_closed(
                ErrorCategory::InvalidInput, "CANDIDATE_DERIVED_VARIABLE_INVALID",
                "derived variables require unique nonconflicting names and declared compatible "
                "operands",
                "derived_variables");
            return generated;
        }
    }

    std::map<std::string, std::string> current;
    std::set<std::string> deduplication;
    const auto visit = [&](const auto &self, const std::size_t variable_index) -> void {
        if (generated.candidates.size() >= specification.generation_budget) {
            generated.budget_exhausted = true;
            return;
        }
        if (variable_index != specification.variables.size()) {
            const auto &variable = specification.variables[variable_index];
            for (const auto &value : variable.values) {
                current[variable.name] = value;
                self(self, variable_index + 1);
                if (generated.budget_exhausted) {
                    break;
                }
            }
            current.erase(variable.name);
            return;
        }
        for (const auto &constraint : specification.hard_constraints) {
            if (!constraint_satisfied(constraint, current)) {
                generated.infeasibility_reasons.push_back(
                    constraint.reason.empty() ? "hard_constraint_rejected" : constraint.reason);
                return;
            }
        }
        const std::string canonical = canonical_values(current);
        if (!deduplication.insert(canonical).second) {
            ++generated.duplicate_count;
            return;
        }
        GeneratedCandidate candidate;
        candidate.values = current;
        candidate.canonical_digest = candidate_values_digest(current);
        candidate.candidate_id = specification.space_id + "::" + candidate.canonical_digest;
        try {
            for (const auto &derived : specification.derived_variables) {
                candidate.derived_values[derived.name] = derive(derived, current);
            }
        } catch (const std::exception &exception) {
            generated.infeasibility_reasons.push_back(exception.what());
            return;
        }
        generated.candidates.push_back(std::move(candidate));
    };
    visit(visit, 0);
    if (generated.candidates.empty()) {
        generated.result = contract_fail_closed(
            ErrorCategory::InvalidInput, "CANDIDATE_SPACE_INFEASIBLE",
            "hard constraints produced no feasible candidates", "hard_constraints");
    }
    return generated;
}

CandidateExplorationResult
execute_candidate_exploration(const std::vector<GeneratedCandidate> &candidates,
                              const CandidatePromotionPolicy &policy) {
    CandidateExplorationResult exploration;
    exploration.result = contract_success();
    if (candidates.empty()) {
        exploration.result = contract_fail_closed(
            ErrorCategory::InvalidInput, "CANDIDATE_EXECUTION_EMPTY",
            "candidate execution requires at least one generated candidate", "candidates");
        exploration.stop_reason = "no_feasible_candidates";
        return exploration;
    }
    if (!std::isfinite(policy.slo_p99_limit_us) || policy.slo_p99_limit_us < 0.0 ||
        !std::isfinite(policy.slo_boundary_fraction) || policy.slo_boundary_fraction < 0.0 ||
        policy.slo_boundary_fraction > 1.0 || !std::isfinite(policy.uncertainty_threshold) ||
        policy.uncertainty_threshold < 0.0 || policy.max_execution_transfers == 0 ||
        policy.max_execution_transfers > kCandidateExplorationMaxTransfers) {
        exploration.result = contract_fail_closed(
            ErrorCategory::InvalidInput, "CANDIDATE_PROMOTION_POLICY_INVALID",
            "promotion thresholds and execution budget must be within their declared ranges",
            "promotion_policy");
        exploration.stop_reason = "invalid_promotion_policy";
        return exploration;
    }
    std::set<std::string> candidate_ids;
    std::set<std::string> candidate_execution_digests;
    std::uint64_t total_candidate_transfers = 0;
    for (const auto &candidate : candidates) {
        if (candidate.candidate_id.empty() || candidate.canonical_digest.empty() ||
            !candidate_ids.insert(candidate.candidate_id).second) {
            exploration.result = contract_fail_closed(
                ErrorCategory::InvalidInput, "CANDIDATE_IDENTITY_INVALID",
                "candidate execution requires unique identities and canonical input digests",
                "candidates");
            exploration.stop_reason = "invalid_candidate_identity";
            return exploration;
        }
        if (candidate.canonical_digest != candidate_values_digest(candidate.values)) {
            exploration.result =
                contract_fail_closed(ErrorCategory::ContractViolation, "CANDIDATE_DIGEST_MISMATCH",
                                     "candidate digest does not match its canonical input values",
                                     candidate.candidate_id);
            exploration.stop_reason = "candidate_digest_mismatch";
            return exploration;
        }
        try {
            static_cast<void>(candidate_number(candidate, "uncertainty_score", 0.0));
            static_cast<void>(candidate_boolean(candidate, "tail_risk", false));
        } catch (const std::exception &exception) {
            exploration.result = contract_fail_closed(
                ErrorCategory::InvalidInput, "CANDIDATE_PROMOTION_INPUT_REJECTED",
                exception.what(), candidate.candidate_id);
            exploration.stop_reason = "candidate_promotion_input_rejected";
            return exploration;
        }
        try {
            const std::string execution_digest =
                candidate_values_digest(normalized_candidate_execution_values(candidate));
            if (!candidate_execution_digests.insert(execution_digest).second) {
                exploration.result = contract_fail_closed(
                    ErrorCategory::InvalidInput, "CANDIDATE_INPUT_DUPLICATED",
                    "candidate execution requires unique normalized input configurations",
                    candidate.candidate_id);
                exploration.stop_reason = "duplicate_candidate_input";
                return exploration;
            }
            const std::uint64_t request_count =
                candidate_unsigned_integer(candidate, "request_count", 8);
            if (request_count == 0) {
                throw std::invalid_argument("candidate request_count must be positive");
            }
            if (request_count > policy.max_execution_transfers - total_candidate_transfers) {
                exploration.result = contract_fail_closed(
                    ErrorCategory::InvalidInput, "CANDIDATE_EXECUTION_BUDGET_EXCEEDED",
                    "candidate exploration exceeds the bounded aggregate transfer budget",
                    candidate.candidate_id);
                exploration.stop_reason = "candidate_execution_budget_exceeded";
                return exploration;
            }
            total_candidate_transfers += request_count;
        } catch (const std::exception &exception) {
            exploration.result = contract_fail_closed(
                ErrorCategory::InvalidInput, "CANDIDATE_ANALYTICAL_RUN_REJECTED",
                exception.what(), candidate.candidate_id);
            exploration.stop_reason = "candidate_analytical_run_rejected";
            return exploration;
        }
    }
    for (const auto &candidate : candidates) {
        CandidateExecutionRecord record;
        record.candidate = candidate;
        try {
            record.analytical_run = run_candidate(candidate, FidelityTier::Analytical);
        } catch (const std::exception &exception) {
            exploration.result = contract_fail_closed(ErrorCategory::InvalidInput,
                                                      "CANDIDATE_ANALYTICAL_RUN_REJECTED",
                                                      exception.what(), candidate.candidate_id);
            exploration.stop_reason = "candidate_analytical_run_rejected";
            return exploration;
        }
        exploration.records.push_back(std::move(record));
    }
    std::sort(exploration.records.begin(), exploration.records.end(),
              [](const auto &left, const auto &right) {
                  if (left.analytical_run.p99_latency_us.point !=
                      right.analytical_run.p99_latency_us.point) {
                      return left.analytical_run.p99_latency_us.point <
                             right.analytical_run.p99_latency_us.point;
                  }
                  return left.candidate.candidate_id < right.candidate.candidate_id;
              });
    for (std::size_t index = 0; index < exploration.records.size(); ++index) {
        auto &record = exploration.records[index];
        record.analytical_rank = index + 1;
        if (index < policy.top_k) {
            record.promotion_reasons.push_back("top_k");
        }
        const double p99 = record.analytical_run.p99_latency_us.point;
        if (policy.slo_p99_limit_us > 0.0 &&
            std::abs(p99 - policy.slo_p99_limit_us) <=
                policy.slo_p99_limit_us * policy.slo_boundary_fraction) {
            record.promotion_reasons.push_back("slo_boundary");
        }
        try {
            if (candidate_number(record.candidate, "uncertainty_score", 0.0) >=
                policy.uncertainty_threshold) {
                record.promotion_reasons.push_back("uncertainty");
            }
            if (candidate_boolean(record.candidate, "tail_risk", false)) {
                record.promotion_reasons.push_back("tail_risk");
            }
        } catch (const std::exception &exception) {
            exploration.result = contract_fail_closed(
                ErrorCategory::InvalidInput, "CANDIDATE_PROMOTION_INPUT_REJECTED", exception.what(),
                record.candidate.candidate_id);
            exploration.stop_reason = "candidate_promotion_input_rejected";
            return exploration;
        }
        record.promoted_to_des = !record.promotion_reasons.empty();
        if (record.promoted_to_des) {
            try {
                const auto request_count = static_cast<std::uint64_t>(
                    candidate_number(record.candidate, "request_count", 8.0));
                if (request_count > policy.max_execution_transfers - total_candidate_transfers) {
                    exploration.result = contract_fail_closed(
                        ErrorCategory::InvalidInput, "CANDIDATE_EXECUTION_BUDGET_EXCEEDED",
                        "candidate exploration exceeds the bounded aggregate Analytical and DES "
                        "transfer budget",
                        record.candidate.candidate_id);
                    exploration.stop_reason = "candidate_execution_budget_exceeded";
                    return exploration;
                }
                total_candidate_transfers += request_count;
                record.des_run = run_candidate(record.candidate, FidelityTier::DES);
            } catch (const std::exception &exception) {
                exploration.result =
                    contract_fail_closed(ErrorCategory::InvalidInput, "CANDIDATE_DES_RUN_REJECTED",
                                         exception.what(), record.candidate.candidate_id);
                exploration.stop_reason = "candidate_des_run_rejected";
                return exploration;
            }
            const std::size_t common = std::min(record.analytical_run.state_digests.size(),
                                                record.des_run.state_digests.size());
            for (std::size_t state = 0; state < common; ++state) {
                if (record.analytical_run.state_digests[state] !=
                    record.des_run.state_digests[state]) {
                    record.has_state_divergence = true;
                    record.first_state_divergence_index = state;
                    break;
                }
            }
            if (!record.has_state_divergence &&
                record.analytical_run.state_digests.size() != record.des_run.state_digests.size()) {
                record.has_state_divergence = true;
                record.first_state_divergence_index = common;
            }
        }
    }
    std::vector<CandidateExecutionRecord *> final_order;
    final_order.reserve(exploration.records.size());
    for (auto &record : exploration.records) {
        final_order.push_back(&record);
    }
    std::sort(final_order.begin(), final_order.end(), [](const auto *left, const auto *right) {
        const double left_score = left->promoted_to_des ? left->des_run.p99_latency_us.point
                                                        : left->analytical_run.p99_latency_us.point;
        const double right_score = right->promoted_to_des
                                       ? right->des_run.p99_latency_us.point
                                       : right->analytical_run.p99_latency_us.point;
        if (left_score != right_score) {
            return left_score < right_score;
        }
        return left->candidate.candidate_id < right->candidate.candidate_id;
    });
    for (std::size_t index = 0; index < final_order.size(); ++index) {
        final_order[index]->final_rank = index + 1;
    }
    exploration.stop_reason = "all_analytical_runs_complete_and_promoted_des_budget_drained";
    return exploration;
}

} // namespace Core
} // namespace TileSim
