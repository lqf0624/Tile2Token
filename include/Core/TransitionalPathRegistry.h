#ifndef TILESIM_CORE_TRANSITIONAL_PATH_REGISTRY_H
#define TILESIM_CORE_TRANSITIONAL_PATH_REGISTRY_H

#include <string>
#include <vector>

namespace TileSim {
namespace Core {

enum class TransitionalPathClassification {
    CompatibilityOnly,
    LegacyCompatibility
};

struct TransitionalPathRecord {
    std::string path_name;
    TransitionalPathClassification classification = TransitionalPathClassification::CompatibilityOnly;
    std::string classification_label;
    std::string preferred_entrypoint;
    std::string purpose;
    std::string retirement_trigger;
    bool allowed_for_default_execution = false;
};

const std::vector<TransitionalPathRecord>& transitional_path_registry();
const TransitionalPathRecord* find_transitional_path(const std::string& path_name);
bool is_transitional_path(const std::string& path_name);

} // namespace Core
} // namespace TileSim

#endif // TILESIM_CORE_TRANSITIONAL_PATH_REGISTRY_H
