#include "Core/ExecutionPartitionTrace.h"
#include "Core/JsonValue.h"
#include "Core/SimulationTypes.h"
#include <cmath>
#include <set>
#include <stdexcept>
namespace TileSim::Core {
namespace {
void require(bool ok, const char *message) {
    if (!ok)
        throw std::runtime_error(std::string("EXECUTION_PARTITION_TRACE_INVALID: ") + message);
}
void keys(const JsonObject &o, const std::set<std::string> &fields) {
    require(o.size() == fields.size(), "all declared fields required");
    for (const auto &[key, value] : o) {
        (void)value;
        require(fields.count(key), "unknown field");
    }
}
std::string text(const JsonObject &o, const char *key) {
    require(o.at(key).is_string() && !o.at(key).as_string().empty(), "nonempty string required");
    return o.at(key).as_string();
}
std::vector<uint64_t> integers(const JsonValue &v) {
    require(v.is_array() && v.as_array().size() <= 8, "bounded integer coordinate array required");
    std::vector<uint64_t> out;
    for (const auto &x : v.as_array()) {
        require(x.is_number() && std::isfinite(x.as_number()) && x.as_number() >= 0 &&
                    x.as_number() <= 9007199254740991. &&
                    std::floor(x.as_number()) == x.as_number(),
                "exact integer required");
        out.push_back(static_cast<uint64_t>(x.as_number()));
    }
    return out;
}
std::vector<std::string> strings(const JsonValue &v) {
    require(v.is_array() && v.as_array().size() <= 1000000, "bounded string array required");
    std::vector<std::string> out;
    std::set<std::string> seen;
    for (const auto &x : v.as_array()) {
        require(x.is_string() && !x.as_string().empty(), "nonempty string required");
        require(seen.insert(x.as_string()).second, "duplicate array entry");
        out.push_back(x.as_string());
    }
    return out;
}
} // namespace
Execution::TilePartitionDescription parse_execution_partition_trace(const std::string &json) {
    require(json.size() <= 64ULL * 1024 * 1024, "input size budget exceeded");
    const auto root = JsonParser(json).parse();
    require(root.is_object(), "object required");
    return parse_execution_partition_object(root.as_object());
}
Execution::TilePartitionDescription parse_execution_partition_object(const JsonObject &o) {
    keys(o, {"schema_version", "partition_reference", "source_kind", "evidence", "slices"});
    require(text(o, "schema_version") == "tilesim.execution_partition.v1", "unsupported schema");
    Execution::TilePartitionDescription p;
    p.partition_reference = text(o, "partition_reference");
    const auto source = text(o, "source_kind");
    if (source == "compiler_derived")
        p.source_kind = Execution::PartitionSourceKind::CompilerDerived;
    else if (source == "generated")
        p.source_kind = Execution::PartitionSourceKind::Generated;
    else if (source == "observed_trace")
        p.source_kind = Execution::PartitionSourceKind::ObservedTrace;
    else
        require(false, "unknown source kind");
    require(o.at("evidence").is_object(), "evidence object required");
    const auto &e = o.at("evidence").as_object();
    keys(e, {"source_mode", "source_id", "generation_method", "calibration_level",
             "allowed_claim_scope", "observed_fields", "inferred_fields"});
    p.evidence.source_mode = text(e, "source_mode");
    require(p.evidence.source_mode == "real_trace" || p.evidence.source_mode == "synthetic_trace" ||
                p.evidence.source_mode == "compatibility_harness_trace",
            "unknown source mode");
    require(source != "observed_trace" || p.evidence.source_mode != "synthetic_trace",
            "generated trace cannot claim observed partitions");
    p.evidence.source_id = text(e, "source_id");
    p.evidence.generation_method = text(e, "generation_method");
    p.evidence.calibration_level = text(e, "calibration_level");
    p.evidence.allowed_claim_scope = text(e, "allowed_claim_scope");
    const auto calibration = calibration_level_from_string(p.evidence.calibration_level);
    // Partition consistency is an explicitly weaker, partition-local exploratory claim.
    const auto claim = p.evidence.allowed_claim_scope == "synthetic_consistency"
                           ? AllowedClaimScope::Exploratory
                           : allowed_claim_scope_from_string(p.evidence.allowed_claim_scope);
    require(calibration != CalibrationLevel::Unknown && claim != AllowedClaimScope::Unknown,
            "unknown calibration level or claim scope");
    const bool real = p.evidence.source_mode == "real_trace";
    if (p.evidence.source_mode == "synthetic_trace")
        require(
            calibration == CalibrationLevel::Uncalibrated &&
                claim == AllowedClaimScope::Exploratory,
            "synthetic partitions must remain uncalibrated and exploratory or consistency-only");
    if (!real)
        require(calibration != CalibrationLevel::Calibrated &&
                    calibration != CalibrationLevel::HeldOutValidated &&
                    claim != AllowedClaimScope::CalibratedPrediction &&
                    claim != AllowedClaimScope::HeldOutValidation,
                "non-real partitions cannot claim calibrated or held-out evidence");
    if (claim == AllowedClaimScope::HeldOutValidation)
        require(real && calibration == CalibrationLevel::HeldOutValidated,
                "held-out claim requires real held-out evidence");
    if (claim == AllowedClaimScope::CalibratedPrediction)
        require(calibration == CalibrationLevel::Calibrated ||
                    calibration == CalibrationLevel::HeldOutValidated,
                "calibrated prediction requires calibrated evidence");
    p.evidence.observed_fields = strings(e.at("observed_fields"));
    p.evidence.inferred_fields = strings(e.at("inferred_fields"));
    std::set<std::string> observed(p.evidence.observed_fields.begin(),
                                   p.evidence.observed_fields.end());
    for (const auto &field : p.evidence.inferred_fields)
        require(!observed.count(field), "field cannot be both observed and inferred");
    require(o.at("slices").is_array() && !o.at("slices").as_array().empty() &&
                o.at("slices").as_array().size() <= 1000000,
            "bounded nonempty slices required");
    for (const auto &value : o.at("slices").as_array()) {
        require(value.is_object(), "slice object required");
        const auto &s = value.as_object();
        keys(s, {"local_partition_id", "operation_kind", "dependency_partition_ids",
                 "completion_condition", "token_offsets", "tensor_shape", "tensor_offset",
                 "tensor_extent"});
        Execution::TilePartitionSlice slice;
        slice.local_partition_id = text(s, "local_partition_id");
        slice.operation_kind = text(s, "operation_kind");
        slice.dependency_partition_ids = strings(s.at("dependency_partition_ids"));
        slice.completion_condition = text(s, "completion_condition");
        const auto range = integers(s.at("token_offsets"));
        require(range.size() == 2 && range[0] < range[1],
                "nonempty half-open token offsets required");
        slice.token_offsets = {range[0], range[1]};
        slice.tensor_shape = integers(s.at("tensor_shape"));
        slice.tensor_offset = integers(s.at("tensor_offset"));
        slice.tensor_extent = integers(s.at("tensor_extent"));
        require(!slice.tensor_shape.empty(), "tensor shape required");
        p.slices.push_back(std::move(slice));
    }
    return p;
}
} // namespace TileSim::Core
