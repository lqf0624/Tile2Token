#ifndef TILESIM_CORE_CANDIDATE_EXPLORATION_H
#define TILESIM_CORE_CANDIDATE_EXPLORATION_H

#include "Core/PlatformContracts.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace TileSim {
namespace Core {

inline constexpr const char *kCandidateSpaceSchemaVersion = "tilesim.candidate_space.v1";
inline constexpr std::uint64_t kCandidateExplorationMaxTransfers = 100000;

enum class CandidateVariableType { Boolean, Integer, Real, Enumeration };
enum class CandidateConstraintRelation { Equal, NotEqual, LessEqual, GreaterEqual };
enum class CandidateDerivedOperation { Copy, Product, Sum, Concatenate };

struct CandidateVariable {
    std::string name;
    CandidateVariableType type = CandidateVariableType::Enumeration;
    std::vector<std::string> values;
};

struct CandidateConstraint {
    std::string left_variable;
    CandidateConstraintRelation relation = CandidateConstraintRelation::Equal;
    std::string right_operand;
    bool right_operand_is_variable = false;
    std::string reason;
};

struct CandidateDerivedVariable {
    std::string name;
    CandidateDerivedOperation operation = CandidateDerivedOperation::Copy;
    std::string left_variable;
    std::string right_variable;
};

struct CandidateSpaceSpecification {
    std::string schema_version = kCandidateSpaceSchemaVersion;
    std::string space_id;
    std::vector<CandidateVariable> variables;
    std::vector<CandidateConstraint> hard_constraints;
    std::vector<CandidateDerivedVariable> derived_variables;
    std::size_t generation_budget = 0;
};

struct GeneratedCandidate {
    std::string candidate_id;
    std::map<std::string, std::string> values;
    std::map<std::string, std::string> derived_values;
    std::string canonical_digest;
};

struct CandidateGenerationResult {
    ContractResult result;
    std::vector<GeneratedCandidate> candidates;
    std::vector<std::string> infeasibility_reasons;
    bool budget_exhausted = false;
    std::size_t duplicate_count = 0;
};

struct CandidatePromotionPolicy {
    std::size_t top_k = 1;
    double slo_p99_limit_us = 0.0;
    double slo_boundary_fraction = 0.05;
    double uncertainty_threshold = 0.7;
    std::uint64_t max_execution_transfers = kCandidateExplorationMaxTransfers;
};

struct CandidateDeterministicBounds {
    double point = 0.0;
    double lower = 0.0;
    double upper = 0.0;
};

struct CandidateRunInstance {
    std::string run_instance_id;
    std::string candidate_id;
    FidelityTier fidelity = FidelityTier::Analytical;
    std::string input_digest;
    CandidateDeterministicBounds p95_latency_us;
    CandidateDeterministicBounds p99_latency_us;
    CandidateDeterministicBounds throughput_requests_per_second;
    std::string state_schema = "tilesim.candidate.s6_common_state.v1";
    std::vector<std::string> state_digests;
    std::string stop_reason;
};

struct CandidateExecutionRecord {
    GeneratedCandidate candidate;
    CandidateRunInstance analytical_run;
    bool promoted_to_des = false;
    std::vector<std::string> promotion_reasons;
    CandidateRunInstance des_run;
    std::size_t analytical_rank = 0;
    std::size_t final_rank = 0;
    std::size_t first_state_divergence_index = 0;
    bool has_state_divergence = false;
    std::vector<std::string> unresolved_relationships;
};

struct CandidateExplorationResult {
    ContractResult result;
    std::vector<CandidateExecutionRecord> records;
    std::string stop_reason;
};

std::string candidate_values_digest(const std::map<std::string, std::string> &values);
std::string canonical_candidate_number(double value);
std::uint64_t bounded_uniform_candidate_request_count(std::uint64_t requested_request_count,
                                                      std::uint64_t analytical_run_count,
                                                      std::uint64_t maximum_des_run_count,
                                                      std::uint64_t max_execution_transfers);
CandidateGenerationResult generate_candidates(const CandidateSpaceSpecification &specification);
CandidateRunInstance replay_s6_candidate_run(const GeneratedCandidate &candidate,
                                             FidelityTier fidelity);
CandidateExplorationResult
execute_candidate_exploration(const std::vector<GeneratedCandidate> &candidates,
                              const CandidatePromotionPolicy &policy);

} // namespace Core
} // namespace TileSim

#endif // TILESIM_CORE_CANDIDATE_EXPLORATION_H
