#include "Core/DenseDecodeBoundary.h"
#include "Core/DenseModelExecution.h"
#include "Core/DenseStateArchive.h"
#include "Core/JsonValue.h"
#include "DenseArchiveBuildVersion.h"
#include "Core/Sha256.h"
#include <charconv>
#include <set>
#include <stdexcept>
namespace TileSim::Core {
namespace {
void require(bool v, const char *code) {
    if (!v)
        throw std::invalid_argument(code);
}
std::string text(const JsonObject &o, const char *key) {
    const auto &v = o.at(key);
    require(v.is_string() && !v.as_string().empty(), "DECODE_STRING_REQUIRED");
    return v.as_string();
}
uint64_t number(const JsonObject &o, const char *key) {
    const auto &v = o.at(key);
    require(v.is_number(), "DECODE_INTEGER_REQUIRED");
    const auto &s = v.as_number_token();
    uint64_t n = 0;
    const auto r = std::from_chars(s.data(), s.data() + s.size(), n);
    require(r.ec == std::errc{} && r.ptr == s.data() + s.size(), "DECODE_INTEGER_REQUIRED");
    return n;
}
void fields(const JsonObject &o, std::initializer_list<const char *> allowed) {
    std::set<std::string> keys;
    for (auto k : allowed)
        keys.insert(k);
    for (const auto &[k, v] : o) {
        (void)v;
        require(keys.count(k), "DECODE_UNKNOWN_FIELD");
    }
}
std::vector<std::string> placements(const JsonObject &o) {
    std::vector<std::string> p;
    for (const auto &v : o.at("tp_placement").as_array())
        p.push_back(v.as_string());
    require(p.size() == 2 && !p[0].empty() && p[0] != p[1], "DECODE_TP2_INVALID");
    return p;
}
uint64_t stride(const DenseExecutionProfile &p) {
    return p.kv_group_token_bytes(1, p.layers);
}
S4::DeviceResourceProfile device(const DenseExecutionProfile &p) {
    S4::DeviceResourceProfile d;
    d.profile_id = p.device_profile_id;
    d.peak_tflops = p.peak_tflops;
    d.memory_bandwidth_gbps = p.memory_bandwidth_GBps;
    d.launch_overhead_ps = p.launch_overhead_ps;
    d.kernel_efficiency = p.kernel_efficiency;
    return d;
}
void checked(const ContractResult &r) {
    if (!r.succeeded())
        throw std::runtime_error(r.errors.front().code);
}
void supported(const DenseExecutionProfile &p) {
    require(!p.attention_window_tokens && !p.moe_des.enabled && !p.attention_des.enabled && !p.gemm_des.enabled &&
                p.kernel_execution.operations.empty() && p.tilelang_kernels.empty() && p.device_placements.empty() &&
                p.device_performance_profile_json.empty() && p.pd_prefill_device.empty() &&
                p.pd_decode_device.empty(),
            "DECODE_MODEL_VARIANT_UNSUPPORTED");
}
std::string hex(const std::string &s) {
    std::string out;
    for (unsigned char c : s) {
        out += "0123456789abcdef"[c >> 4];
        out += "0123456789abcdef"[c & 15];
    }
    return out;
}
std::string unhex(const std::string &s) {
    require(s.size() % 2 == 0 && s.size() <= DenseArchive::Archive::limit,
            "DECODE_PAYLOAD_SIZE_INVALID");
    std::string out;
    const auto n = [](char c) {
        const auto i = std::string("0123456789abcdef").find(c);
        require(i != std::string::npos, "DECODE_PAYLOAD_HEX_INVALID");
        return i;
    };
    for (size_t i = 0; i < s.size(); i += 2)
        out += static_cast<char>((n(s[i]) << 4) | n(s[i + 1]));
    return out;
}
template <class T> std::string envelope(const T &value, const std::string &schema) {
    auto copy = value;
    DenseArchive::Archive a;
    a(copy);
    return "{\"schema_version\":\"" + schema + "\",\"build_fingerprint\":\"" +
           TILESIM_DENSE_ARCHIVE_LAYOUT + "\",\"payload_sha256\":\"" + Core::sha256_content(a.bytes) +
           "\",\"payload_hex\":\"" + hex(a.bytes) + "\"}";
}
template <class T> T load(const std::string &source, const char *schema) {
    require(source.size() <= DenseArchive::Archive::limit, "DECODE_PAYLOAD_SIZE_INVALID");
    const auto root = JsonParser(source).parse();
    const auto &o = root.as_object();
    fields(o, {"schema_version", "build_fingerprint", "payload_sha256", "payload_hex"});
    require(text(o, "schema_version") == schema &&
                text(o, "build_fingerprint") == TILESIM_DENSE_ARCHIVE_LAYOUT,
            "DECODE_BOUNDARY_VERSION_MISMATCH");
    const auto bytes = unhex(text(o, "payload_hex"));
    require(Core::sha256_content(bytes) == text(o, "payload_sha256"),
            "DECODE_BOUNDARY_CHECKSUM_MISMATCH");
    T value;
    DenseArchive::Archive a(bytes);
    a(value);
    a.finish();
    return value;
}
} // namespace
void enable_prefill_kv_write(DensePrefillBoundary &p) {
    const auto root = JsonParser(p.source_json).parse();
    const auto model = parse_dense_execution_profile(root.as_object());
    const auto &id = p.call.request_ids.at(0);
    require(p.call.phase == Runtime::ModelCallPhase::Prefill && p.call.token_begin.at(id) == 0,
            "DECODE_PREFILL_PRODUCER_INVALID");
    p.resources.kv_write = ResourceKVRange{id,
                                           id,
                                           "tp_group",
                                           p.resources.intents.back().fragment.fragment_id,
                                           p.call.call_id,
                                           p.call.token_end.at(id) * stride(model)};
}
DenseResidentKVBoundary
make_dense_resident_kv_boundary(const DensePrefillBoundary &p,
                                const ResourceBoundaryExecutionResult &result) {
    require(result.des.completed() && p.resources.kv_write.has_value(),
            "DECODE_KV_PRODUCER_INCOMPLETE");
    auto actual_program = p.resources;
    DenseArchive::Archive actual;
    actual(actual_program);
    require(result.input_sha256 == Core::sha256_content(actual.bytes) &&
                result.topology_sha256 == p.topology_sha256,
            "DECODE_PREFILL_PRODUCER_BINDING_MISMATCH");
    const auto root = JsonParser(p.source_json).parse();
    const auto model = parse_dense_execution_profile(root.as_object());
    DenseResidentKVBoundary kv;
    kv.model_id = model.model_id;
    kv.model_revision = model.model_revision;
    kv.owner = p.call.request_ids.at(0);
    kv.pool = "tp_group";
    kv.producer_call_id = p.call.call_id;
    kv.owner_state = result.kv_owner_state;
    kv.context_tokens = p.call.token_end.at(kv.owner);
    kv.ready_time_ps = result.des.logical_time_ps;
    kv.tp_placement = p.tp_placement;
    kv.config = p.resources.kv;
    S7Host owner(kv.config, p.resources.device);
    owner.load_resource_kv_state(kv.owner_state);
    checked(owner.validate_resource_kv_read(kv.owner, kv.owner, kv.pool,
                                            kv.context_tokens * stride(model), kv.ready_time_ps));
    return kv;
}
std::string export_dense_resident_kv_boundary(const DenseResidentKVBoundary &kv) {
    return envelope(kv, "tilesim.dense_resident_kv.v1");
}
DenseResidentKVBoundary import_dense_resident_kv_boundary(const std::string &source) {
    return load<DenseResidentKVBoundary>(source, "tilesim.dense_resident_kv.v1");
}
void validate_dense_decode_boundary(const DenseDecodeBoundary &b, const std::string &topology) {
    const auto &p = b.execution;
    const auto &kv = b.resident;
    require(Core::sha256_content(p.source_json) == p.source_sha256 &&
                Core::sha256_file(topology) == p.topology_sha256,
            "DECODE_SOURCE_OR_TOPOLOGY_MISMATCH");
    const auto root = JsonParser(p.source_json).parse();
    const auto &o = root.as_object();
    fields(o, {"schema_version", "initial_state", "start_time_ps", "call", "tp_placement",
               "dense_execution", "kv_page_bytes", "trace_provenance"});
    require(text(o, "schema_version") == "tilesim.dense_decode_call.v1" &&
                text(o, "initial_state") == "resident_kv_idle_devices",
            "DECODE_SCHEMA_OR_STATE_UNSUPPORTED");
    auto model = parse_dense_execution_profile(o);
    validate_dense_execution_profile(model);
    supported(model);
    const auto &c = o.at("call").as_object();
    fields(c, {"call_id", "batch_id", "iteration_id", "data_owner_id", "prompt_tokens",
               "token_begin", "token_end"});
    const auto id = text(c, "data_owner_id"), call = text(c, "call_id");
    const auto begin = number(c, "token_begin"), end = number(c, "token_end"),
               prompt = number(c, "prompt_tokens");
    require(begin >= 1 && begin < 65536 && end == begin + 1 && prompt > 0 && prompt <= 65536 &&
                prompt + begin <= 65536,
            "DECODE_TOKEN_RANGE_INVALID");
    require(kv.context_tokens == prompt + begin - 1 && kv.owner == id && kv.pool == "tp_group" &&
                kv.tp_placement == placements(o) && kv.model_id == model.model_id &&
                kv.model_revision == model.model_revision && !kv.producer_call_id.empty() &&
                kv.producer_call_id != call,
            "DECODE_KV_OWNER_CONTEXT_OR_TP_MISMATCH");
    require(p.call.phase == Runtime::ModelCallPhase::Decode && p.call.call_id == call &&
                p.call.batch_id == text(c, "batch_id") &&
                p.call.iteration_id == text(c, "iteration_id") &&
                p.call.request_ids == std::vector<std::string>{id} &&
                p.call.token_begin.size() == 1 && p.call.token_end.size() == 1 &&
                p.call.token_begin.at(id) == begin && p.call.token_end.at(id) == end &&
                !p.call.recompute &&
                p.call.moe_routing_mode == Runtime::MoeRoutingMode::NotApplicable,
            "DECODE_CALL_LINEAGE_INVALID");
    require(p.resources.start == number(o, "start_time_ps") &&
                p.resources.start >= kv.ready_time_ps && p.resources.name == call &&
                p.resources.entry == "execution" && p.tp_placement == kv.tp_placement &&
                p.resources.initial_kv_state == kv.owner_state,
            "DECODE_START_OR_STATE_MISMATCH");
    Memory::KVCacheStateMachineConfig expected;
    expected.capacity_bytes = model.kv_capacity_bytes_per_rank;
    expected.page_size_bytes = number(o, "kv_page_bytes");
    auto actual = p.resources.kv, initial = kv.config;
    auto expected_device = device(model), actual_device = p.resources.device;
    DenseArchive::Archive a, d, e;
    a(expected, expected_device);
    d(actual, actual_device);
    e(initial, actual_device);
    require(a.bytes == d.bytes && a.bytes == e.bytes, "DECODE_RESOURCE_CONFIGURATION_MISMATCH");
    const auto bytes = kv.context_tokens * stride(model);
    require(p.resources.kv_read && p.resources.kv_read->owner == id &&
                p.resources.kv_read->content == id && p.resources.kv_read->pool == kv.pool &&
                p.resources.kv_read->bytes == bytes,
            "DECODE_READ_RANGE_INVALID");
    require(p.resources.kv_write && p.resources.kv_write->owner == id &&
                p.resources.kv_write->content == id && p.resources.kv_write->pool == kv.pool &&
                p.resources.kv_write->call_id == call &&
                p.resources.kv_write->bytes == (prompt + begin) * stride(model),
            "DECODE_WRITE_RANGE_INVALID");
    S7Host owner(kv.config, expected_device);
    owner.load_resource_kv_state(kv.owner_state);
    checked(owner.validate_resource_kv_read(id, id, kv.pool, bytes, p.resources.start));
    validate_resource_boundary_program(p.resources, TraceLoader().load_topology_spec(topology));
    const auto &prov = o.at("trace_provenance").as_object();
    require(text(prov, "source_mode") == "synthetic_trace" &&
                text(prov, "calibration_level") == "uncalibrated" &&
                text(prov, "allowed_claim_scope") == "exploratory",
            "DECODE_SOURCE_SCOPE_UNSUPPORTED");
    const std::set<std::string> tp(kv.tp_placement.begin(), kv.tp_placement.end());
    for (const auto &i : p.resources.intents) {
        const auto &f = i.fragment;
        require(f.request_id == id && f.model_execution_call_id == call &&
                    f.batch_id == p.call.batch_id && f.iteration_id == p.call.iteration_id &&
                    f.data_begin_token == begin && f.data_end_token == end,
                "DECODE_FRAGMENT_LINEAGE_INVALID");
        if (i.device_task)
            require(tp.count(i.device_task->placement_id), "DECODE_DEVICE_OUTSIDE_TP");
        if (i.collective_operation)
            require(i.collective_operation->participants == kv.tp_placement,
                    "DECODE_COLLECTIVE_TP_MISMATCH");
    }
}
DenseDecodeBoundary prepare_dense_decode_boundary(const std::string &source,
                                                  const DenseResidentKVBoundary &kv,
                                                  const std::string &topology) {
    const auto root = JsonParser(source).parse();
    const auto &o = root.as_object();
    auto model = parse_dense_execution_profile(o);
    validate_dense_execution_profile(model);
    supported(model);
    const auto &c = o.at("call").as_object();
    DenseDecodeBoundary b;
    b.resident = kv;
    auto &p = b.execution;
    p.source_json = source;
    p.source_sha256 = Core::sha256_content(source);
    p.topology_sha256 = Core::sha256_file(topology);
    p.tp_placement = placements(o);
    const auto id = text(c, "data_owner_id");
    p.call.phase = Runtime::ModelCallPhase::Decode;
    p.call.call_id = text(c, "call_id");
    p.call.batch_id = text(c, "batch_id");
    p.call.iteration_id = text(c, "iteration_id");
    p.call.request_ids = {id};
    p.call.token_begin[id] = number(c, "token_begin");
    p.call.token_end[id] = number(c, "token_end");
    p.resources.name = p.call.call_id;
    p.resources.entry = "execution";
    p.resources.start = number(o, "start_time_ps");
    p.resources.kv = kv.config;
    p.resources.device = device(model);
    p.resources.initial_kv_state = kv.owner_state;
    const auto bytes = kv.context_tokens * stride(model);
    require(kv.config.page_size_bytes > 0 && bytes <= 9007199254740991ULL,
            "DECODE_KV_RANGE_INVALID");
    p.resources.kv_read = ResourceKVRange{id, id, kv.pool, "", p.call.call_id, bytes};
    S1RuntimeRequest r;
    r.request_id = id;
    r.model_id = model.model_id;
    r.prompt_tokens = number(c, "prompt_tokens");
    r.decode_tokens = p.call.token_end.at(id);
    r.tp_degree = 2;
    r.participants = p.tp_placement;
    std::map<std::string, S1RuntimeRequest> requests{{id, r}};
    std::map<std::string, uint64_t> allocated{
        {id, ((bytes + kv.config.page_size_bytes - 1) / kv.config.page_size_bytes) *
                 kv.config.page_size_bytes}};
    model.explicit_rank_execution = true;
    p.resources.intents =
        build_dense_execution(model, p.call, requests, allocated, kv.config.page_size_bytes);
    const auto &prov = o.at("trace_provenance").as_object();
    for (auto &i : p.resources.intents) {
        i.event_time_ps = p.resources.start;
        if (i.device_task)
            i.device_task->ready_time_ps = p.resources.start;
        auto &e = i.fragment.partition_evidence;
        e.source_mode = text(prov, "source_mode");
        e.source_id = text(prov, "source_id");
        e.generation_method = text(prov, "generation_path");
        e.calibration_level = text(prov, "calibration_level");
        e.allowed_claim_scope = text(prov, "allowed_claim_scope");
    }
    p.resources.kv_write =
        ResourceKVRange{id,
                        id,
                        kv.pool,
                        p.resources.intents.back().fragment.fragment_id,
                        p.call.call_id,
                        (r.prompt_tokens + p.call.token_begin.at(id)) * stride(model)};
    validate_dense_decode_boundary(b, topology);
    return b;
}
std::string export_dense_decode_boundary(const DenseDecodeBoundary &p,
                                         const std::string &topology) {
    validate_dense_decode_boundary(p, topology);
    return envelope(p, "tilesim.dense_decode_fragments.v1");
}
DenseDecodeBoundary import_dense_decode_boundary(const std::string &source,
                                                 const std::string &topology) {
    auto p = load<DenseDecodeBoundary>(source, "tilesim.dense_decode_fragments.v1");
    validate_dense_decode_boundary(p, topology);
    return p;
}
} // namespace TileSim::Core
