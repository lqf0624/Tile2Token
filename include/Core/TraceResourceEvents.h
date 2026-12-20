#pragma once

#include "Core/ExecutionPartitionProgram.h"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace TileSim::Core {

// Trace facts are resource demands. Physical KV pages and network completion
// remain owned by their respective DES state machines.
struct TraceEventEvidence {
    std::string source_mode;
    std::string source_id;
    std::string calibration_level;
    std::string allowed_claim_scope;
    std::string generation_method;
    std::vector<std::string> observed_fields;
    std::vector<std::string> inferred_fields;
};

struct TraceKvEvents {
    TraceEventEvidence evidence;
    std::map<PartitionWindowKey, uint64_t> required_resident_bytes;
};

using TraceFlowKey = std::pair<PartitionWindowKey, std::string>;
struct TraceFlowDemand {
    uint64_t bytes = 0;
    uint64_t chunk_bytes = 0;
};
struct TraceNetworkEvents {
    TraceEventEvidence evidence;
    std::map<TraceFlowKey, TraceFlowDemand> demands;
};

TraceKvEvents parse_trace_kv_events(const std::string &json);
TraceNetworkEvents parse_trace_network_events(const std::string &json);
void validate_trace_resource_events(const ExecutionPartitionProgram &partitions,
                                    const TraceKvEvents *kv, const TraceNetworkEvents *network);
} // namespace TileSim::Core
