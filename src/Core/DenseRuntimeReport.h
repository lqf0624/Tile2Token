#pragma once

#include "DenseRuntimePlan.h"
#include "Core/DenseModelExecution.h"

namespace TileSim::Core::DenseRuntime {

// Streaming and retained journals feed the same completion index.
struct CommitIndex {
    size_t commit_count = 0, scanned_operations = 0;
    std::map<std::string, uint64_t> completed_at;
    std::set<std::string> completed_network;
    std::map<std::string, uint64_t> committed_control_times;

    void record_commit(const SimulationEventIngressRecord &record, const S7HostResult &output,
                       bool stream_commits);
};

void finalize_report(
    S7HostResult &output, const Plan &plan,
    const std::map<std::string, std::unique_ptr<Fabric::IFabricModule>> &modules,
    const std::map<std::string, std::vector<FragmentResourceIntent>> &stages,
    const std::map<std::string, std::pair<std::string, size_t>> &stage_location,
    const Execution::FragmentBufferState &buffers, size_t retired_fragment_count,
    size_t demand_count, const CommitIndex &commits);

} // namespace TileSim::Core::DenseRuntime
