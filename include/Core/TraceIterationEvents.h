#pragma once

#include "Core/RuntimeReplay.h"

#include <string>
#include <vector>

namespace TileSim::Core {

// Ordered model-execution calls are iteration facts. Runtime and resource
// completion times are still computed on the shared DES timeline.
struct TraceIterationEvidence {
    std::string source_mode;
    std::string source_id;
    std::string calibration_level;
    std::string allowed_claim_scope;
    std::string generation_method;
    std::vector<std::string> observed_fields;
    std::vector<std::string> inferred_fields;
};
struct TraceIterationEvents {
    TraceIterationEvidence evidence;
    RuntimeReplayProgram replay;
};

TraceIterationEvents parse_trace_iteration_events(const std::string &json);
} // namespace TileSim::Core
