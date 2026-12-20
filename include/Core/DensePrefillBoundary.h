#pragma once
#include "Core/ResourceBoundaryExecution.h"
namespace TileSim::Core {
// An executable, idle-resource boundary product, not a runtime/history checkpoint.
struct DensePrefillBoundary {
    std::string source_json, source_sha256, topology_sha256;
    std::vector<std::string> tp_placement;
    Runtime::ModelExecutionCall call;
    ResourceBoundaryProgram resources;
};
DensePrefillBoundary prepare_dense_prefill_boundary(const std::string &,
                                                    const std::string &topology_path);
void validate_dense_prefill_boundary(const DensePrefillBoundary &,
                                     const std::string &topology_path);
std::string export_dense_prefill_boundary(const DensePrefillBoundary &,
                                          const std::string &topology_path);
DensePrefillBoundary import_dense_prefill_boundary(const std::string &,
                                                   const std::string &topology_path);
} // namespace TileSim::Core
