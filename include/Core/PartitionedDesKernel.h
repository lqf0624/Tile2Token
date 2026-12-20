#ifndef TILESIM_CORE_PARTITIONED_DES_KERNEL_H
#define TILESIM_CORE_PARTITIONED_DES_KERNEL_H

#include "Core/DeterministicDesKernel.h"
#include "Core/SimulationTypes.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace TileSim {
namespace Core {

inline constexpr const char *kPartitionedDesSchemaVersion = "tilesim.simulation.partitioned_des.v1";
inline constexpr const char *kPartitionedDesStateSummarySchemaVersion =
    "tilesim.simulation.partitioned_des_state_summary.v1";
inline constexpr size_t kPartitionedDesMaxPartitions = 64;
inline constexpr size_t kPartitionedDesMaxStreamRecords = 1000000;

enum class PartitionedDesFallbackPolicy { FailClosed, SingleProcessReference };
enum class PartitionedDesExecutionMode { Partitioned, SingleProcessFallback, Failed };

struct DesPartitionSpec {
    std::string partition_id;
    std::vector<std::string> subject_ids;
};

struct PartitionedDesConfiguration {
    std::string schema_version = kPartitionedDesSchemaVersion;
    uint64_t synchronization_window_ps = 1;
    size_t max_stream_records = 10000;
    PartitionedDesFallbackPolicy fallback_policy =
        PartitionedDesFallbackPolicy::SingleProcessReference;
    TraceProvenance provenance;
    std::vector<DesPartitionSpec> partitions;
};

struct PartitionedDesStreamRecord {
    uint64_t window_start_ps = 0;
    uint64_t window_end_ps = 0;
    std::string partition_id;
    size_t committed_event_count = 0;
    std::string committed_event_digest;
};

struct PartitionedDesStateSummary {
    std::string schema_version = kPartitionedDesStateSummarySchemaVersion;
    uint64_t logical_time_ps = 0;
    size_t partition_count = 0;
    size_t synchronization_window_count = 0;
    size_t committed_event_count = 0;
    size_t pending_event_count = 0;
    std::string committed_event_digest;
    TraceProvenance provenance;
    std::string validation_lane = "partitioned_vs_single_process_differential";
    std::string claim_scope = "engineering_execution_consistency_only";
    size_t stream_record_count = 0;
    size_t total_stream_record_count = 0;
    bool stream_records_truncated = false;
};

struct PartitionedDesDifferential {
    bool compared = false;
    bool matched = false;
    std::string partitioned_digest;
    std::string reference_digest;
    std::string mismatch_code;
};

struct PartitionedDesRunResult {
    ContractResult result;
    PartitionedDesExecutionMode execution_mode = PartitionedDesExecutionMode::Failed;
    DesRunResult selected_result;
    PartitionedDesDifferential differential;
    PartitionedDesStateSummary state_summary;
    std::vector<PartitionedDesStreamRecord> stream_records;
    std::string fallback_reason;

    bool completed() const noexcept;
};

struct PartitionedDesCheckpointArchive;

class PartitionedDesKernel {
  public:
    PartitionedDesRunResult run(const DesRunConfiguration &configuration,
                                const SimulationEventIngressBatch &initial_events,
                                const PartitionedDesConfiguration &partitioning) const;

    PartitionedDesRunResult resume(const DesRunConfiguration &configuration,
                                   const DesCheckpoint &checkpoint,
                                   const PartitionedDesConfiguration &partitioning) const;

    PartitionedDesRunResult resume(const DesRunConfiguration &configuration,
                                   const PartitionedDesCheckpointArchive &archive,
                                   const PartitionedDesConfiguration &partitioning) const;
};

std::string to_string(PartitionedDesFallbackPolicy policy);
std::string to_string(PartitionedDesExecutionMode mode);
std::string to_json(const PartitionedDesStateSummary &summary);

} // namespace Core
} // namespace TileSim

#endif
