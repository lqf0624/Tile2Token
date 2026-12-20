#ifndef TILESIM_CORE_TRACE_PACKAGE_ADAPTER_H
#define TILESIM_CORE_TRACE_PACKAGE_ADAPTER_H

#include "Core/SimulationTypes.h"

#include <string>
#include <map>
#include <vector>

namespace TileSim {
namespace Core {

struct TracePackageArtifact {
    std::string semantic_role;
    std::string relative_path;
    std::string sha256;
    std::string usage = "evidence_only";
};

struct TracePackageEntry {
    SubsystemId boundary = SubsystemId::S0;
    std::string trace_kind;
    std::string relative_path;
    std::string sha256;
};

struct TracePackageManifest {
    std::string schema_version;
    std::string package_id;
    std::string producer_name;
    std::string producer_version;
    std::string experiment_id;
    std::string physical_run_id;
    std::string upstream_manifest_path;
    std::string upstream_manifest_sha256;
    TraceProvenance provenance;
    TracePackageEntry entry;
    std::vector<TracePackageArtifact> artifacts;
};

struct ResolvedTracePackage {
    TracePackageManifest manifest;
    std::string manifest_path;
    std::string entry_trace_path;
    std::string entry_trace_content;
    std::string iteration_event_content;
    std::string execution_partition_content;
    std::string kv_event_content;
    std::string network_event_content;
    // Every semantic role is captured here during manifest validation.  The
    // object normalizer and the hosted run both consume these immutable
    // strings; neither path re-opens a package file.
    std::map<std::string, std::string> artifact_contents_by_role;
    bool request_semantics_bound = false;
    bool batch_semantics_bound = false;
};

struct TracePackageLoadResult {
    bool valid = false;
    ResolvedTracePackage package;
    std::vector<std::string> errors;
};

TracePackageLoadResult load_trace_package_manifest(const std::string &path) noexcept;
std::string to_json(const TracePackageLoadResult &result);

} // namespace Core
} // namespace TileSim

#endif // TILESIM_CORE_TRACE_PACKAGE_ADAPTER_H
