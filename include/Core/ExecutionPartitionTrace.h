#pragma once
#include "Core/JsonValue.h"
#include "S2_Execution/ExecutionFragmentBuilder.h"
#include <string>
namespace TileSim::Core {
// Normalized boundary input. Source-specific compiler/profiler conversion is upstream.
Execution::TilePartitionDescription parse_execution_partition_trace(const std::string &json);
Execution::TilePartitionDescription parse_execution_partition_object(const JsonObject &object);
} // namespace TileSim::Core
