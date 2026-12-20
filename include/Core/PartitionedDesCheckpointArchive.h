#ifndef TILESIM_CORE_PARTITIONED_DES_CHECKPOINT_ARCHIVE_H
#define TILESIM_CORE_PARTITIONED_DES_CHECKPOINT_ARCHIVE_H

#include "Core/PartitionedDesKernel.h"

#include <cstddef>
#include <string>

namespace TileSim {
namespace Core {

inline constexpr const char *kPartitionedDesCheckpointArchiveSchemaVersion =
    "tilesim.simulation.partitioned_des_checkpoint_archive.v1";
inline constexpr size_t kPartitionedDesCheckpointArchiveMaxBytes = 64U * 1024U * 1024U;
inline constexpr size_t kPartitionedDesCheckpointArchiveMaxStringBytes = 1U * 1024U * 1024U;

struct PartitionedDesCheckpointArchive {
    std::string schema_version = kPartitionedDesCheckpointArchiveSchemaVersion;
    std::string partition_configuration_digest;
    std::string archive_digest;
    TraceProvenance provenance;
    DesCheckpoint checkpoint;
};

struct PartitionedDesCheckpointArchiveResult {
    ContractResult result;
    PartitionedDesCheckpointArchive archive;

    bool succeeded() const noexcept;
};

std::string partitioned_des_configuration_digest(const PartitionedDesConfiguration &partitioning);

PartitionedDesCheckpointArchiveResult
make_partitioned_des_checkpoint_archive(const DesRunConfiguration &configuration,
                                        const DesCheckpoint &checkpoint,
                                        const PartitionedDesConfiguration &partitioning) noexcept;

ContractResult validate_partitioned_des_checkpoint_archive(
    const DesRunConfiguration &configuration, const PartitionedDesCheckpointArchive &archive,
    const PartitionedDesConfiguration &partitioning) noexcept;

std::string to_json(const PartitionedDesCheckpointArchive &archive);

PartitionedDesCheckpointArchiveResult
parse_partitioned_des_checkpoint_archive(const std::string &json) noexcept;

ContractResult
write_partitioned_des_checkpoint_archive(const std::string &path,
                                         const PartitionedDesCheckpointArchive &archive) noexcept;

PartitionedDesCheckpointArchiveResult
read_partitioned_des_checkpoint_archive(const std::string &path) noexcept;

} // namespace Core
} // namespace TileSim

#endif
