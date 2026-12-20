#ifndef TILESIM_S0_WORKLOAD_WORKLOAD_LOADER_H
#define TILESIM_S0_WORKLOAD_WORKLOAD_LOADER_H

#include "Core/SimulationTypes.h"
#include "S0_Workload/WorkloadModel.h"

#include <string>

namespace TileSim {
namespace Workload {

struct WorkloadTraceArtifact {
    WorkloadTrace trace;
    TileSim::Core::TraceProvenance provenance;
};

class SyntheticGenerator {
public:
    WorkloadTraceArtifact generate_with_provenance(const SyntheticProfile& profile,
                                                   const RuntimeConfig& runtime_config,
                                                   const std::string& trace_name,
                                                   const std::string& source_id = "") const;
    WorkloadTrace generate(const SyntheticProfile& profile,
                           const RuntimeConfig& runtime_config,
                           const std::string& trace_name) const;
};

class WorkloadLoader {
public:
    WorkloadTraceArtifact load_with_provenance_from_file(const std::string& path) const;
    WorkloadTrace load_from_file(const std::string& path) const;

    static void validate_request(const RequestRecord& request);
    static void validate_runtime_config(const RuntimeConfig& runtime_config);
    static void validate_trace(const WorkloadTrace& trace);
};

} // namespace Workload
} // namespace TileSim

#endif // TILESIM_S0_WORKLOAD_WORKLOAD_LOADER_H
