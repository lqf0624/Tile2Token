#include "Core/DensePrefillBoundary.h"
#include "Core/CalibrationProfileJson.h"
#include "Core/DenseModelExecution.h"
#include "Core/DenseStateArchive.h"
#include "Core/ExecutionPartitionProgram.h"
#include "Core/JsonValue.h"
#include "Core/TextSupport.h"
#include "DenseArchiveBuildVersion.h"
#include "Core/Sha256.h"
#include <charconv>
#include <set>
#include <stdexcept>
namespace TileSim::Core {
namespace {
void require(bool v, const std::string &error) {
    if (!v)
        throw std::invalid_argument(error);
}
void fields(const JsonObject &o, std::initializer_list<const char *> allowed) {
    std::set<std::string> keys;
    for (auto key : allowed)
        keys.insert(key);
    for (const auto &[key, value] : o) {
        (void)value;
        require(keys.count(key), "DENSE_PREFILL_UNKNOWN_FIELD: " + key);
    }
}
const JsonValue &at(const JsonObject &o, const char *key) {
    const auto i = o.find(key);
    require(i != o.end(), std::string("DENSE_PREFILL_FIELD_REQUIRED: ") + key);
    return i->second;
}
std::string text(const JsonObject &o, const char *key) {
    const auto &v = at(o, key);
    require(v.is_string() && !v.as_string().empty(),
            std::string("DENSE_PREFILL_STRING_REQUIRED: ") + key);
    return v.as_string();
}
uint64_t number(const JsonObject &o, const char *key) {
    const auto &v = at(o, key);
    require(v.is_number(), "DENSE_PREFILL_INTEGER_REQUIRED");
    const auto &s = v.as_number_token();
    uint64_t n = 0;
    const auto r = std::from_chars(s.data(), s.data() + s.size(), n);
    require(r.ec == std::errc{} && r.ptr == s.data() + s.size(), "DENSE_PREFILL_INTEGER_REQUIRED");
    return n;
}
S4::DeviceResourceProfile device_profile(const DenseExecutionProfile &p) {
    S4::DeviceResourceProfile d;
    d.profile_id = p.device_profile_id;
    d.peak_tflops = p.peak_tflops;
    d.memory_bandwidth_gbps = p.memory_bandwidth_GBps;
    d.launch_overhead_ps = p.launch_overhead_ps;
    d.kernel_efficiency = p.kernel_efficiency;
    return d;
}
std::string encode(const DensePrefillBoundary &p) {
    auto copy = p;
    DenseArchive::Archive a;
    a(copy);
    return a.bytes;
}
std::string hex(const std::string &bytes) {
    std::string out;
    out.reserve(bytes.size() * 2);
    for (unsigned char c : bytes) {
        out += "0123456789abcdef"[c >> 4];
        out += "0123456789abcdef"[c & 15];
    }
    return out;
}
std::string unhex(const std::string &s) {
    require(s.size() % 2 == 0 && s.size() <= DenseArchive::Archive::limit,
            "DENSE_PREFILL_PAYLOAD_SIZE_INVALID");
    std::string out;
    out.reserve(s.size() / 2);
    const auto nibble = [](char c) {
        const auto i = std::string("0123456789abcdef").find(c);
        require(i != std::string::npos, "DENSE_PREFILL_PAYLOAD_HEX_INVALID");
        return i;
    };
    for (size_t i = 0; i < s.size(); i += 2)
        out += static_cast<char>((nibble(s[i]) << 4) | nibble(s[i + 1]));
    return out;
}
} // namespace
void validate_dense_prefill_boundary(const DensePrefillBoundary &p,
                                     const std::string &topology_path) {
    require(Core::sha256_content(p.source_json) == p.source_sha256 &&
                Core::sha256_file(topology_path) == p.topology_sha256,
            "DENSE_PREFILL_SOURCE_OR_TOPOLOGY_MISMATCH");
    require(p.call.phase == Runtime::ModelCallPhase::Prefill && p.call.request_ids.size() == 1 &&
                !p.call.call_id.empty() && p.resources.entry == "execution",
            "DENSE_PREFILL_CALL_INVALID");
    const auto root = JsonParser(p.source_json).parse();
    const auto &o = root.as_object();
    require(text(o, "schema_version") == "tilesim.dense_prefill_call.v1" &&
                text(o, "initial_state") == "idle",
            "DENSE_PREFILL_SCHEMA_OR_INITIAL_STATE_UNSUPPORTED");
    const auto &source_call = at(o, "call").as_object();
    const auto id = text(source_call, "data_owner_id");
    require(p.call.call_id == text(source_call, "call_id") &&
                p.call.batch_id == text(source_call, "batch_id") &&
                p.call.iteration_id == text(source_call, "iteration_id") &&
                p.call.request_ids.front() == id && p.call.token_begin.size() == 1 &&
                p.call.token_end.size() == 1 &&
                p.call.token_begin.at(id) == number(source_call, "token_begin") &&
                p.call.token_end.at(id) == number(source_call, "token_end") &&
                p.call.token_begin.at(id) == 0 && p.call.token_end.at(id) > 0 &&
                p.call.token_end.at(id) <= 65536 && !p.call.recompute &&
                p.call.moe_routing_mode == Runtime::MoeRoutingMode::NotApplicable,
            "DENSE_PREFILL_SOURCE_CALL_MISMATCH");
    std::vector<std::string> source_placement;
    for (const auto &v : at(o, "tp_placement").as_array())
        source_placement.push_back(v.as_string());
    auto profile = parse_dense_execution_profile(o);
    validate_dense_execution_profile(profile);
    auto expected_device = device_profile(profile);
    auto actual_device = p.resources.device;
    DenseArchive::Archive expected, actual;
    expected(expected_device);
    actual(actual_device);
    require(source_placement == p.tp_placement && p.resources.name == p.call.call_id &&
                p.resources.start == number(o, "start_time_ps") &&
                p.resources.kv.capacity_bytes == profile.kv_capacity_bytes_per_rank &&
                p.resources.kv.page_size_bytes == number(o, "kv_page_bytes") &&
                expected.bytes == actual.bytes,
            "DENSE_PREFILL_SOURCE_CONFIG_MISMATCH");

    require(p.tp_placement.size() == 2 && p.tp_placement[0] != p.tp_placement[1],
            "DENSE_PREFILL_TP_PLACEMENT_INVALID");
    validate_resource_boundary_program(p.resources,
                                       TraceLoader().load_topology_spec(topology_path));
    const std::set<std::string> placements(p.tp_placement.begin(), p.tp_placement.end());
    for (const auto &i : p.resources.intents) {
        const auto &f = i.fragment;
        require(f.model_execution_call_id == p.call.call_id && f.batch_id == p.call.batch_id &&
                    f.iteration_id == p.call.iteration_id &&
                    f.request_id == p.call.request_ids.front() &&
                    f.data_begin_token == p.call.token_begin.at(f.request_id) &&
                    f.data_end_token == p.call.token_end.at(f.request_id),
                "DENSE_PREFILL_FRAGMENT_LINEAGE_INVALID");
        require(!f.partition_reference.empty() &&
                    f.partition_evidence.source_mode == "synthetic_trace" &&
                    f.partition_evidence.allowed_claim_scope == "exploratory",
                "DENSE_PREFILL_FRAGMENT_SOURCE_INVALID");
        if (i.device_task)
            require(placements.count(i.device_task->placement_id),
                    "DENSE_PREFILL_DEVICE_OUTSIDE_TP");
        if (i.collective_operation)
            require(i.collective_operation->participants == p.tp_placement,
                    "DENSE_PREFILL_COLLECTIVE_TP_MISMATCH");
    }
}
DensePrefillBoundary prepare_dense_prefill_boundary(const std::string &source,
                                                    const std::string &topology_path) {
    const auto root = JsonParser(source).parse();
    require(root.is_object(), "DENSE_PREFILL_OBJECT_REQUIRED");
    const auto &o = root.as_object();
    fields(o,
           {"schema_version", "initial_state", "start_time_ps", "call", "tp_placement",
            "dense_execution", "kv_page_bytes", "trace_provenance", "execution_partition_program"});
    require(text(o, "schema_version") == "tilesim.dense_prefill_call.v1" &&
                text(o, "initial_state") == "idle",
            "DENSE_PREFILL_SCHEMA_OR_INITIAL_STATE_UNSUPPORTED");
    auto profile = parse_dense_execution_profile(o);
    validate_dense_execution_profile(profile);
    require(!profile.attention_window_tokens && !profile.moe_des.enabled && !profile.attention_des.enabled &&
                !profile.gemm_des.enabled && profile.kernel_execution.operations.empty() && profile.tilelang_kernels.empty() &&
                profile.pd_prefill_device.empty() && profile.pd_decode_device.empty() &&
                profile.device_placements.empty() &&
                profile.device_performance_profile_json.empty(),
            "DENSE_PREFILL_MODEL_VARIANT_UNSUPPORTED");
    const auto &prov = at(o, "trace_provenance").as_object();
    require(text(prov, "source_mode") == "synthetic_trace" &&
                text(prov, "calibration_level") == "uncalibrated" &&
                text(prov, "allowed_claim_scope") == "exploratory",
            "DENSE_PREFILL_SOURCE_SCOPE_UNSUPPORTED");
    DensePrefillBoundary p;
    p.source_json = source;
    p.source_sha256 = Core::sha256_content(source);
    p.topology_sha256 = Core::sha256_file(topology_path);
    p.resources.start = number(o, "start_time_ps");
    const auto &placements = at(o, "tp_placement");
    require(placements.is_array(), "DENSE_PREFILL_TP_PLACEMENT_INVALID");
    for (const auto &v : placements.as_array()) {
        require(v.is_string(), "DENSE_PREFILL_TP_PLACEMENT_INVALID");
        p.tp_placement.push_back(v.as_string());
    }
    require(p.tp_placement.size() == 2, "DENSE_PREFILL_TP2_REQUIRED");
    const auto &call = at(o, "call").as_object();
    fields(call,
           {"call_id", "batch_id", "iteration_id", "data_owner_id", "token_begin", "token_end"});
    p.call.call_id = text(call, "call_id");
    p.call.batch_id = text(call, "batch_id");
    p.call.iteration_id = text(call, "iteration_id");
    const auto id = text(call, "data_owner_id");
    p.call.request_ids = {id};
    p.call.token_begin[id] = number(call, "token_begin");
    p.call.token_end[id] = number(call, "token_end");
    require(p.call.token_begin[id] == 0 && p.call.token_end[id] > 0 &&
                p.call.token_end[id] <= 65536,
            "DENSE_PREFILL_FRESH_TOKEN_RANGE_REQUIRED");
    p.resources.name = p.call.call_id;
    p.resources.entry = "execution";
    p.resources.kv.page_size_bytes = number(o, "kv_page_bytes");
    p.resources.kv.capacity_bytes = profile.kv_capacity_bytes_per_rank;
    p.resources.device = device_profile(profile);
    S1RuntimeRequest request;
    request.request_id = id;
    request.model_id = profile.model_id;
    request.prompt_tokens = p.call.token_end.at(id);
    request.tp_degree = 2;
    request.participants = p.tp_placement;
    const std::map<std::string, S1RuntimeRequest> sources{{id, request}};
    std::map<std::string, uint64_t> allocated;
    const bool partition = o.count("execution_partition_program");
    profile.explicit_rank_execution = !partition;
    p.resources.intents = build_dense_execution(profile, p.call, sources, allocated,
                                                p.resources.kv.page_size_bytes, partition);
    if (partition) {
        auto program =
            parse_execution_partition_program(profile_json(o.at("execution_partition_program")));
        S1RuntimeTrace trace;
        trace.dense_execution = profile;
        trace.requests = {request};
        validate_partition_program(program, trace, TraceLoader().load_topology_spec(topology_path));
        require(program.buffers.empty(), "DENSE_PREFILL_PARTITION_BUFFERS_UNSUPPORTED");
        require(program.device_compute_lanes.empty(),
                "DENSE_PREFILL_PARTITION_DEVICE_COMPUTE_LANES_UNSUPPORTED");
        require(!program.network_proxy_progress,
                "DENSE_PREFILL_PARTITION_NETWORK_PROXY_PROGRESS_UNSUPPORTED");
        std::set<PartitionWindowKey> consumed;
        p.resources.intents =
            build_partition_execution(program, p.call, std::move(p.resources.intents), consumed);
        require(consumed.size() == program.windows.size(),
                "DENSE_PREFILL_UNUSED_PARTITION_WINDOWS");
    }
    for (auto &i : p.resources.intents) {
        i.event_time_ps = p.resources.start;
        if (i.device_task) {
            require(!i.device_task->kernel_launch, "DENSE_PREFILL_KERNEL_LAUNCH_UNSUPPORTED");
            if (i.device_task->placement_id.empty())
                i.device_task->placement_id = p.tp_placement.front();
            i.device_task->ready_time_ps = p.resources.start;
        }
        auto &e = i.fragment.partition_evidence;
        e.source_mode = "synthetic_trace";
        e.source_id = text(prov, "source_id");
        e.generation_method = text(prov, "generation_path");
        e.calibration_level = "uncalibrated";
        e.allowed_claim_scope = "exploratory";
    }
    validate_dense_prefill_boundary(p, topology_path);
    return p;
}
std::string export_dense_prefill_boundary(const DensePrefillBoundary &p,
                                          const std::string &topology_path) {
    validate_dense_prefill_boundary(p, topology_path);
    const auto bytes = encode(p);
    return "{\"schema_version\":\"tilesim.dense_prefill_fragments.v1\",\"build_fingerprint\":\"" +
           std::string(TILESIM_DENSE_ARCHIVE_LAYOUT) + "\",\"payload_sha256\":\"" +
           Core::sha256_content(bytes) + "\",\"payload_hex\":\"" + hex(bytes) + "\"}";
}
DensePrefillBoundary import_dense_prefill_boundary(const std::string &source,
                                                   const std::string &topology_path) {
    require(source.size() <= DenseArchive::Archive::limit, "DENSE_PREFILL_EXPORT_SIZE_LIMIT");
    const auto root = JsonParser(source).parse();
    const auto &o = root.as_object();
    fields(o, {"schema_version", "build_fingerprint", "payload_sha256", "payload_hex"});
    require(text(o, "schema_version") == "tilesim.dense_prefill_fragments.v1" &&
                text(o, "build_fingerprint") == TILESIM_DENSE_ARCHIVE_LAYOUT,
            "DENSE_PREFILL_EXPORT_VERSION_MISMATCH");
    const auto bytes = unhex(text(o, "payload_hex"));
    require(Core::sha256_content(bytes) == text(o, "payload_sha256"),
            "DENSE_PREFILL_EXPORT_CHECKSUM_MISMATCH");
    DensePrefillBoundary p;
    DenseArchive::Archive a(bytes);
    a(p);
    a.finish();
    validate_dense_prefill_boundary(p, topology_path);
    return p;
}
} // namespace TileSim::Core
