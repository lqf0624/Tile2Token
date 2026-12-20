#pragma once

#include "Core/LayerAdapters.h"

#include <utility>

namespace TileSim::Core::layer_detail {

SubsystemExecutionRequest with_selected_runtime_input(const SubsystemExecutionRequest& input);

std::string normalize_fabric_request_id(const std::string& request_id);

std::vector<std::pair<uint64_t, uint64_t>> explicit_queue_wait_intervals(
    const Fabric::ExecutionRecord& record);

void refresh_runtime_feedback(const SubsystemExecutionRequest& request,
                              SubsystemExecutionResult& result,
                              const Fabric::SimulationReport* completed_fabric);

SystemMetricsInput build_system_metrics_input_for_host(
    const Fabric::SimulationReport &report,
    const std::map<std::string, S1RuntimeRequestSummary> &runtime_request_summaries,
    bool include_request_attribution);

bool boundary_expects_resource_convergence(const SubsystemExecutionRequest& request);

ValidationReport build_validation_report(const S7HostRequest& request,
                                         const S7ExecutionEnvelope& envelope,
                                         const SubsystemExecutionResult& result,
                                         bool has_tail_cause_chain_report,
                                         const TailCauseChainReport* tail_cause_chain_report);

} // namespace TileSim::Core::layer_detail
