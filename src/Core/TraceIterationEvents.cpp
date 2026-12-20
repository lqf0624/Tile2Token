#include "Core/TraceIterationEvents.h"

#include "Core/JsonValue.h"

#include <algorithm>
#include <set>
#include <stdexcept>

namespace TileSim::Core {
namespace {
void require(bool valid, const char *message) {
    if (!valid)
        throw std::invalid_argument(std::string("TRACE_ITERATION_EVENTS_INVALID: ") + message);
}
const JsonObject &object(const JsonValue &value) {
    require(value.is_object(), "object required");
    return value.as_object();
}
void keys(const JsonObject &value, const std::set<std::string> &expected) {
    require(value.size() == expected.size(), "missing or unknown field");
    for (const auto &[name, ignored] : value) {
        (void)ignored;
        require(expected.count(name) != 0U, "unknown field");
    }
}
std::string string(const JsonObject &value, const char *field) {
    const auto found = value.find(field);
    require(found != value.end() && found->second.is_string() && !found->second.as_string().empty(),
            "nonempty string required");
    return found->second.as_string();
}
std::vector<std::string> strings(const JsonObject &value, const char *field) {
    const auto found = value.find(field);
    require(found != value.end() && found->second.is_array(), "string array required");
    std::set<std::string> seen;
    std::vector<std::string> result;
    for (const auto &item : found->second.as_array()) {
        require(item.is_string() && !item.as_string().empty() &&
                    seen.insert(item.as_string()).second,
                "unique nonempty field name required");
        result.push_back(item.as_string());
    }
    return result;
}
} // namespace

TraceIterationEvents parse_trace_iteration_events(const std::string &json) {
    require(json.size() <= 64ULL * 1024 * 1024, "size budget exceeded");
    const JsonValue parsed = JsonParser(json).parse();
    const JsonObject &root = object(parsed);
    keys(root, {"schema_version", "evidence", "runtime_replay"});
    require(string(root, "schema_version") == "tilesim.iteration_events.v1", "schema unsupported");
    const JsonObject &proof = object(root.at("evidence"));
    keys(proof, {"source_mode", "source_id", "calibration_level", "allowed_claim_scope",
                 "generation_method", "observed_fields", "inferred_fields"});
    TraceIterationEvents result;
    result.evidence = {string(proof, "source_mode"),       string(proof, "source_id"),
                       string(proof, "calibration_level"), string(proof, "allowed_claim_scope"),
                       string(proof, "generation_method"), strings(proof, "observed_fields"),
                       strings(proof, "inferred_fields")};
    const std::set<std::string> required{"call_order", "batch_id", "iteration_id",
                                         "phase",      "members",  "token_windows"};
    std::set<std::string> declared(result.evidence.observed_fields.begin(),
                                   result.evidence.observed_fields.end());
    for (const auto &field : result.evidence.inferred_fields)
        require(declared.insert(field).second, "field cannot be both observed and inferred");
    require(declared == required, "iteration-field provenance incomplete or unknown");
    require(result.evidence.source_mode == "real_trace" ||
                result.evidence.source_mode == "synthetic_trace" ||
                result.evidence.source_mode == "compatibility_harness_trace",
            "source mode unsupported");
    result.replay = parse_runtime_replay(root);
    require(result.replay.enabled(), "nonempty replay required");
    return result;
}
} // namespace TileSim::Core
