#ifndef TILESIM_CORE_CANONICAL_TRACE_GENERATION_H
#define TILESIM_CORE_CANONICAL_TRACE_GENERATION_H

#include "Core/SimulationTypes.h"
#include "S0_Workload/WorkloadModel.h"

#include <string>

namespace TileSim {
namespace Core {

struct GeneratedTraceArtifact {
    std::string boundary;
    std::string trace_name;
    TraceProvenance provenance;
    Workload::WorkloadTrace s0_trace;
    S1RuntimeTrace s1_trace;
    S2ExecutionTrace s2_trace;
    S3MemoryTrace s3_trace;
    S4DeviceTrace s4_trace;
    S5CollectiveTrace s5_trace;
};

struct GeneratedTraceWriteResult {
    std::string summary_json;
};

TraceProvenance derive_s1_generation_provenance(const TraceProvenance& s0_provenance,
                                                const std::string& source_id);
GeneratedTraceArtifact generate_canonical_trace_from_synthetic_s0(const std::string& boundary,
                                                                  const std::string& trace_path);
GeneratedTraceWriteResult write_generated_trace_artifact(const GeneratedTraceArtifact& artifact,
                                                         const std::string& output_path,
                                                         std::string* error_message = nullptr);
bool write_s0_workload_trace(const std::string& path,
                             const Workload::WorkloadTrace& trace,
                             const TraceProvenance& provenance);
bool write_s1_runtime_trace(const std::string& path,
                            const S1RuntimeTrace& trace,
                            const TraceProvenance& provenance);
bool write_s2_execution_trace(const std::string& path,
                              const S2ExecutionTrace& trace,
                              const TraceProvenance& provenance);
bool write_s3_memory_trace(const std::string& path,
                           const S3MemoryTrace& trace,
                           const TraceProvenance& provenance);
bool write_s4_device_trace(const std::string& path,
                           const S4DeviceTrace& trace,
                           const TraceProvenance& provenance);
bool write_s5_collective_trace(const std::string& path,
                               const S5CollectiveTrace& trace,
                               const TraceProvenance& provenance);

} // namespace Core
} // namespace TileSim

#endif // TILESIM_CORE_CANONICAL_TRACE_GENERATION_H
