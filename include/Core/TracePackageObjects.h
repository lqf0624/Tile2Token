#ifndef TILESIM_CORE_TRACE_PACKAGE_OBJECTS_H
#define TILESIM_CORE_TRACE_PACKAGE_OBJECTS_H

#include "Core/TracePackageAdapter.h"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace TileSim::Core {

// Stable, package-local identity used by all normalized records.  This is a
// value object rather than a state owner: runtime, KV, device, collective and
// network modules continue to own their physical state.
struct TracePackageIdentity {
    std::string package_id;
    std::string experiment_id;
    std::string physical_run_id;
    TraceProvenance provenance;
};

struct TracePackageRequestObject {
    std::string request_id;
    std::string model_id;
    uint64_t arrival_time_ps = 0;
    uint64_t input_tokens = 0;
    uint64_t output_tokens = 0;
    int64_t priority = 0;
    std::vector<std::string> observed_fields;
    std::vector<std::string> inferred_fields;
};

struct TracePackageBatchObject {
    std::string batch_id;
    std::string model_id;
    uint64_t start_time_ps = 0;
    std::vector<std::string> request_ids;
    std::vector<std::string> iteration_ids;
    std::vector<std::string> observed_fields;
    std::vector<std::string> inferred_fields;
};

struct TracePackageModelCallObject {
    std::string call_id;
    std::string batch_id;
    std::string iteration_id;
    std::string phase;
    std::vector<std::string> request_ids;
    std::map<std::string, uint64_t> token_begin;
    std::map<std::string, uint64_t> token_end;
    std::vector<std::string> observed_fields;
    std::vector<std::string> inferred_fields;
};

struct TracePackageExecutionWindowObject {
    std::string window_key;
    std::string model_execution_call_id;
    std::string request_id;
    std::string phase;
    uint64_t token_begin = 0;
    uint64_t token_end = 0;
    std::vector<std::string> fragment_ids;
    std::string source_id;
    std::string generation_method;
    std::vector<std::string> observed_fields;
    std::vector<std::string> inferred_fields;
};

struct TracePackageKvDemandObject {
    std::string window_key;
    std::string request_id;
    std::string phase;
    uint64_t token_begin = 0;
    uint64_t token_end = 0;
    uint64_t required_resident_bytes = 0;
    std::vector<std::string> observed_fields;
    std::vector<std::string> inferred_fields;
};

struct TracePackageNetworkDemandObject {
    std::string flow_key;
    std::string window_key;
    std::string local_partition_id;
    std::string request_id;
    std::string phase;
    uint64_t token_begin = 0;
    uint64_t token_end = 0;
    uint64_t bytes = 0;
    uint64_t chunk_bytes = 0;
    std::vector<std::string> observed_fields;
    std::vector<std::string> inferred_fields;
};

struct TracePackageParentChildLink {
    std::string parent_kind;
    std::string parent_id;
    std::string child_kind;
    std::string child_id;
};

struct TracePackageRoleSummary {
    std::string role;
    std::string schema_version;
    std::string usage;
    std::string status; // executable, evidence_only, or missing
    std::string source_mode;
    std::string source_id;
    std::string generation_method;
    std::string calibration_level;
    std::string allowed_claim_scope;
    uint64_t object_count = 0;
    std::vector<std::string> observed_fields;
    std::vector<std::string> inferred_fields;
};

struct TracePackageObjectLoadResult {
    bool valid = false;
    TracePackageIdentity identity;
    std::string snapshot_digest;
    std::map<std::string, TracePackageRequestObject> requests_by_id;
    std::map<std::string, TracePackageBatchObject> batches_by_id;
    std::map<std::string, TracePackageModelCallObject> model_calls_by_id;
    std::vector<std::string> model_call_order;
    std::map<std::string, TracePackageExecutionWindowObject> execution_windows_by_key;
    std::map<std::string, TracePackageKvDemandObject> kv_demands_by_window;
    std::map<std::string, TracePackageNetworkDemandObject> network_demands_by_flow_key;
    std::vector<TracePackageParentChildLink> parent_child_links;
    std::vector<TracePackageRoleSummary> role_summaries;
    std::vector<std::string> missing_roles;
    std::vector<std::string> evidence_only_roles;
    std::vector<std::string> executable_roles;
    std::vector<std::string> inferred_fields;
    std::vector<std::string> cross_package_reference_errors;
    std::vector<std::string> loaded_event_inputs;
    std::vector<std::string> errors;
};

// Consumes only the content snapshots produced by load_trace_package_manifest.
// The function is noexcept so a malformed local fixture fails closed with a
// stable error string instead of escaping through inspect or run.
TracePackageObjectLoadResult
load_trace_package_objects(const ResolvedTracePackage &package,
                           bool external_execution_partitions_available = false) noexcept;

std::string to_json(const TracePackageObjectLoadResult &result);

} // namespace TileSim::Core

#endif // TILESIM_CORE_TRACE_PACKAGE_OBJECTS_H
