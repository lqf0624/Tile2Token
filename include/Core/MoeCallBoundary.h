#pragma once
#include "Core/DensePrefillBoundary.h"
namespace TileSim::Core {
// Offline-observed single Prefill call, idle resources; no online routing prediction.
DensePrefillBoundary prepare_moe_call_boundary(const std::string &, const std::string &topology);
void validate_moe_call_boundary(const DensePrefillBoundary &, const std::string &topology);
std::string export_moe_call_boundary(const DensePrefillBoundary &, const std::string &topology);
DensePrefillBoundary import_moe_call_boundary(const std::string &, const std::string &topology);
void validate_moe_call_graph(const DenseExecutionProfile &, const Runtime::ModelExecutionCall &,
                             const S1RuntimeRequest &, const ResourceBoundaryProgram &,
                             const std::string &topology);
std::vector<FragmentResourceIntent>
expand_offline_moe_call(const DenseExecutionProfile &, const Runtime::ModelExecutionCall &,
                        const std::map<std::string, S1RuntimeRequest> &,
                        std::map<std::string, uint64_t> &allocated, uint64_t page_bytes);
std::string canonical_resource_execution(const S7ResourceSemanticReport &);
} // namespace TileSim::Core
