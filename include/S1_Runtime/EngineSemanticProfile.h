#ifndef TILESIM_S1_RUNTIME_ENGINE_SEMANTIC_PROFILE_H
#define TILESIM_S1_RUNTIME_ENGINE_SEMANTIC_PROFILE_H

#include "Core/PlatformContracts.h"

#include <string>
#include <vector>

namespace TileSim {
namespace Runtime {

enum class EngineSchedulerKind { DecodeFirst, PrefixReuseFirst, InflightCapacityFirst, JointDecodePrefill, PrefillFirst, RunningFirstFcfs };

struct EngineSemanticProfile {
    std::string engine_type;
    std::string semantic_version;
    EngineSchedulerKind scheduler_kind = EngineSchedulerKind::DecodeFirst;
    std::vector<std::string> decision_triggers;
    std::vector<TileSim::Core::TargetStateDomain> owned_state;
    std::vector<std::string> ordered_decisions;
    std::vector<std::string> tie_breaking_rules;
    std::vector<std::string> cache_interactions;
    std::vector<std::string> output_contracts;
    std::vector<std::string> supported_features;
    std::vector<std::string> unsupported_features;
};

struct EngineSemanticProfileLoadResult {
    TileSim::Core::ContractResult result;
    EngineSemanticProfile profile;

    bool succeeded() const noexcept;
};

class EngineSemanticProfileRegistry {
  public:
    static EngineSemanticProfileLoadResult load(const std::string &engine_type,
                                                const std::string &semantic_version) noexcept;
    static TileSim::Core::ContractResult
    validate_requested_features(const EngineSemanticProfile &profile,
                                const std::vector<std::string> &requested_features) noexcept;
    static std::vector<EngineSemanticProfile> supported_profiles();
};

bool uses_iteration_token_budget(EngineSchedulerKind kind) noexcept;
std::string to_string(EngineSchedulerKind kind);

} // namespace Runtime
} // namespace TileSim

#endif // TILESIM_S1_RUNTIME_ENGINE_SEMANTIC_PROFILE_H
