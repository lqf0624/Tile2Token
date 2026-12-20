#ifndef TILESIM_CORE_MECHANISM_CONTRACTS_H
#define TILESIM_CORE_MECHANISM_CONTRACTS_H

#include "Core/PlatformContracts.h"

#include <cstdint>
#include <string>
#include <vector>

namespace TileSim {
namespace Core {

inline constexpr const char *kMechanismContractSchemaVersion = "tilesim.mechanism.definition.v1";

enum class MechanismWriteMode : std::uint8_t { Observe, Merge, Exclusive };
enum class MechanismRelationshipKind : std::uint8_t {
    Independent,
    Ordered,
    MergedWrite,
    ExclusiveWrite,
    StructurallyIncompatible
};

struct MechanismWritableTarget {
    TargetStateDomain domain = TargetStateDomain::GlobalTimeline;
    std::string field;
    MechanismWriteMode mode = MechanismWriteMode::Observe;
};

struct MechanismDefinition {
    std::string schema_version = kMechanismContractSchemaVersion;
    std::string mechanism_id;
    std::string mechanism_version;
    SubsystemId owner_subsystem = SubsystemId::S6;
    FidelityTier minimum_fidelity = FidelityTier::Analytical;
    std::vector<std::string> triggers;
    std::vector<std::string> readable_state;
    std::vector<std::string> internal_state;
    std::vector<std::string> actions;
    std::vector<MechanismWritableTarget> writable_targets;
    std::vector<std::string> invariants;
    std::vector<std::string> stop_conditions;
};

struct MechanismRelationship {
    // Ordered relationships are directed: left_mechanism_id executes before
    // right_mechanism_id. Other relationship kinds describe the pair.
    std::string left_mechanism_id;
    std::string right_mechanism_id;
    MechanismRelationshipKind kind = MechanismRelationshipKind::Independent;
    std::string shared_target;
    std::string reason;
};

ContractResult validate_mechanism_definition(const MechanismDefinition &definition);
ContractResult
validate_mechanism_composition(const std::vector<MechanismDefinition> &definitions,
                               const std::vector<MechanismRelationship> &relationships);
std::vector<MechanismDefinition> reference_s6_mechanisms();
std::vector<MechanismRelationship> reference_s6_mechanism_relationships();
std::string to_string(MechanismWriteMode mode);
std::string to_string(MechanismRelationshipKind kind);

} // namespace Core
} // namespace TileSim

#endif // TILESIM_CORE_MECHANISM_CONTRACTS_H
