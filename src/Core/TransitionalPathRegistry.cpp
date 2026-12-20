#include "Core/TransitionalPathRegistry.h"

namespace TileSim {
namespace Core {

namespace {

const char* preferred_hosted_entrypoint() {
    return "TileSimCLI run --mode dev --from S1 --to S6";
}

} // namespace

const std::vector<TransitionalPathRecord>& transitional_path_registry() {
    static const std::vector<TransitionalPathRecord> registry = {
        {
            "direct_fabric_scenario",
            TransitionalPathClassification::CompatibilityOnly,
            "compatibility_only",
            preferred_hosted_entrypoint(),
            "Low-level Fabric scenario debugging and regression replay.",
            "Retire as a user-facing path after host equivalence coverage proves the hosted run entrypoint can replay the same Fabric scenarios.",
            false
        },
#ifdef TILESIM_LEGACY_FABRIC
        {
            "legacy_layer_s6",
            TransitionalPathClassification::LegacyCompatibility,
            "legacy_compatibility",
            preferred_hosted_entrypoint(),
            "Legacy Fabric CLI compatibility for older topology/workload smoke tests.",
            "Retire after legacy topology smoke coverage moves behind hosted execution or a dedicated debug-only tool.",
            false
        }
#endif
    };
    return registry;
}

const TransitionalPathRecord* find_transitional_path(const std::string& path_name) {
    for (const auto& record : transitional_path_registry()) {
        if (record.path_name == path_name) {
            return &record;
        }
    }
    return nullptr;
}

bool is_transitional_path(const std::string& path_name) {
    return find_transitional_path(path_name) != nullptr;
}

} // namespace Core
} // namespace TileSim
