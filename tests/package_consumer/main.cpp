#include "Core/PartitionedDesCheckpointArchive.h"

int main() {
    TileSim::Core::PartitionedDesStateSummary summary;
    const std::string schema = TileSim::Core::kPartitionedDesCheckpointArchiveSchemaVersion;
    return TileSim::Core::to_json(summary).empty() || schema.empty() ? 1 : 0;
}
