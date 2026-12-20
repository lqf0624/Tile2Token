#include "Core/TraceResourceEvents.h"

#include "Core/JsonValue.h"

#include <algorithm>
#include <set>
#include <stdexcept>

namespace TileSim::Core {
namespace {
void require(bool ok, const char *message) {
    if (!ok)
        throw std::invalid_argument(std::string("TRACE_RESOURCE_EVENTS_INVALID: ") + message);
}
const JsonObject &object(const JsonValue &value) {
    require(value.is_object(), "object required");
    return value.as_object();
}
void keys(const JsonObject &value, const std::set<std::string> &expected) {
    require(value.size() == expected.size(), "missing or unknown field");
    for (const auto &[key, ignored] : value) {
        (void)ignored;
        require(expected.count(key) != 0U, "unknown field");
    }
}
std::string string(const JsonObject &value, const char *key) {
    const auto found = value.find(key);
    require(found != value.end() && found->second.is_string() && !found->second.as_string().empty(),
            "nonempty string required");
    return found->second.as_string();
}
std::vector<std::string> strings(const JsonObject &value, const char *key) {
    const auto found = value.find(key);
    require(found != value.end() && found->second.is_array(), "string array required");
    std::vector<std::string> result;
    std::set<std::string> unique;
    for (const auto &item : found->second.as_array()) {
        require(item.is_string() && !item.as_string().empty() &&
                    unique.insert(item.as_string()).second,
                "nonempty unique field names required");
        result.push_back(item.as_string());
    }
    return result;
}
uint64_t integer(const JsonObject &value, const char *key) {
    const auto found = value.find(key);
    require(found != value.end() && found->second.is_number(), "integer required");
    const auto &token = found->second.as_number_token();
    require(!token.empty() && token[0] != '-' &&
                token.find_first_not_of("0123456789") == std::string::npos,
            "exact nonnegative integer required");
    uint64_t number = 0;
    for (char digit : token) {
        require(number <= (9007199254740991ULL - static_cast<unsigned>(digit - '0')) / 10,
                "integer exceeds exact JSON range");
        number = number * 10 + static_cast<unsigned>(digit - '0');
    }
    return number;
}
PartitionWindowKey window_key(const JsonObject &row) {
    const std::string phase = string(row, "phase");
    require(phase == "prefill" || phase == "decode", "phase unsupported");
    const uint64_t begin = integer(row, "token_begin"), end = integer(row, "token_end");
    require(begin < end && end <= 2097152, "token window invalid");
    return {string(row, "request_id"), phase == "prefill", begin, end};
}
TraceEventEvidence evidence(const JsonObject &root) {
    const auto &value = object(root.at("evidence"));
    keys(value, {"source_mode", "source_id", "calibration_level", "allowed_claim_scope",
                 "generation_method", "observed_fields", "inferred_fields"});
    TraceEventEvidence result{
        string(value, "source_mode"),       string(value, "source_id"),
        string(value, "calibration_level"), string(value, "allowed_claim_scope"),
        string(value, "generation_method"), strings(value, "observed_fields"),
        strings(value, "inferred_fields")};
    require(result.source_mode == "synthetic_trace" || result.source_mode == "real_trace" ||
                result.source_mode == "compatibility_harness_trace",
            "source mode unsupported");
    require(!result.observed_fields.empty() || !result.inferred_fields.empty(),
            "event-field provenance required");
    for (const auto &field : result.observed_fields)
        require(std::find(result.inferred_fields.begin(), result.inferred_fields.end(), field) ==
                    result.inferred_fields.end(),
                "field cannot be both observed and inferred");
    return result;
}
void fields(const TraceEventEvidence &evidence, const std::set<std::string> &allowed) {
    std::set<std::string> declared;
    for (const auto &field : evidence.observed_fields)
        declared.insert(field);
    for (const auto &field : evidence.inferred_fields)
        declared.insert(field);
    require(declared == allowed, "demand-field provenance incomplete or unknown");
}
const JsonArray &rows(const JsonObject &root) {
    const auto &value = root.at("events");
    require(value.is_array() && !value.as_array().empty() && value.as_array().size() <= 100000,
            "bounded nonempty events required");
    return value.as_array();
}
} // namespace

TraceKvEvents parse_trace_kv_events(const std::string &json) {
    require(json.size() <= 64ULL * 1024 * 1024, "size budget exceeded");
    const JsonValue parsed = JsonParser(json).parse();
    const auto &root = object(parsed);
    keys(root, {"schema_version", "evidence", "events"});
    require(string(root, "schema_version") == "tilesim.kv_cache_events.v1",
            "KV schema unsupported");
    TraceKvEvents result;
    result.evidence = evidence(root);
    fields(result.evidence, {"required_resident_bytes"});
    for (const auto &value : rows(root)) {
        const auto &row = object(value);
        keys(row, {"request_id", "phase", "token_begin", "token_end", "required_resident_bytes"});
        require(result.required_resident_bytes
                    .emplace(window_key(row), integer(row, "required_resident_bytes"))
                    .second,
                "duplicate KV window");
    }
    return result;
}

TraceNetworkEvents parse_trace_network_events(const std::string &json) {
    require(json.size() <= 64ULL * 1024 * 1024, "size budget exceeded");
    const JsonValue parsed = JsonParser(json).parse();
    const auto &root = object(parsed);
    keys(root, {"schema_version", "evidence", "events"});
    require(string(root, "schema_version") == "tilesim.network_flow_events.v1",
            "network schema unsupported");
    TraceNetworkEvents result;
    result.evidence = evidence(root);
    fields(result.evidence, {"bytes", "chunk_bytes"});
    for (const auto &value : rows(root)) {
        const auto &row = object(value);
        keys(row, {"request_id", "phase", "token_begin", "token_end", "local_partition_id", "bytes",
                   "chunk_bytes"});
        TraceFlowDemand demand{integer(row, "bytes"), integer(row, "chunk_bytes")};
        require(demand.bytes > 0 && demand.chunk_bytes <= demand.bytes,
                "network demand bytes invalid");
        require(
            result.demands
                .emplace(TraceFlowKey{window_key(row), string(row, "local_partition_id")}, demand)
                .second,
            "duplicate network flow");
    }
    return result;
}

void validate_trace_resource_events(const ExecutionPartitionProgram &partitions,
                                    const TraceKvEvents *kv, const TraceNetworkEvents *network) {
    if (kv) {
        require(kv->required_resident_bytes.size() == partitions.windows.size(),
                "KV events must cover every execution window");
        for (const auto &[key, window] : partitions.windows) {
            const auto &partition_evidence = window.partition.evidence;
            const auto &resource_evidence = kv->evidence;
            const std::string claim =
                partition_evidence.allowed_claim_scope == "synthetic_consistency"
                    ? "exploratory"
                    : partition_evidence.allowed_claim_scope;
            require(partition_evidence.source_mode == resource_evidence.source_mode &&
                        partition_evidence.source_id == resource_evidence.source_id &&
                        partition_evidence.calibration_level ==
                            resource_evidence.calibration_level &&
                        claim == resource_evidence.allowed_claim_scope,
                    "KV and execution partitions have different provenance");
            require(kv->required_resident_bytes.count(key) != 0U,
                    "KV event has no matching execution window");
        }
    }
    if (network) {
        std::size_t communication_count = 0;
        for (const auto &[key, window] : partitions.windows) {
            const auto &partition_evidence = window.partition.evidence;
            const auto &resource_evidence = network->evidence;
            const std::string claim =
                partition_evidence.allowed_claim_scope == "synthetic_consistency"
                    ? "exploratory"
                    : partition_evidence.allowed_claim_scope;
            require(partition_evidence.source_mode == resource_evidence.source_mode &&
                        partition_evidence.source_id == resource_evidence.source_id &&
                        partition_evidence.calibration_level ==
                            resource_evidence.calibration_level &&
                        claim == resource_evidence.allowed_claim_scope,
                    "network and execution partitions have different provenance");
            for (const auto &[id, resource] : window.resources) {
                if (resource.descriptor.participants.empty())
                    continue;
                ++communication_count;
                require(network->demands.count(TraceFlowKey{key, id}) != 0U,
                        "network flow has no matching communication fragment");
            }
        }
        require(network->demands.size() == communication_count,
                "network flows must map one-to-one to communication fragments");
    }
}
} // namespace TileSim::Core
