#include "Core/MoeDecodeBoundary.h"
#include "Core/CalibrationProfileJson.h"
#include "Core/DenseModelExecution.h"
#include "Core/DenseStateArchive.h"
#include "DenseArchiveBuildVersion.h"
#include "Core/Sha256.h"
#include <charconv>
#include <set>
#include <stdexcept>
namespace TileSim::Core {
namespace {
void need(bool value, const char *code) {
    if (!value)
        throw std::runtime_error(code);
}
void fields(const JsonObject &o, std::initializer_list<const char *> names) {
    std::set<std::string> allowed;
    for (auto n : names)
        allowed.insert(n);
    for (const auto &item : o)
        need(allowed.count(item.first), "MOE_DECODE_UNKNOWN_FIELD");
}
std::string text(const JsonObject &o, const char *key) {
    const auto &v = o.at(key);
    need(v.is_string() && !v.as_string().empty(), "MOE_DECODE_STRING_REQUIRED");
    return v.as_string();
}
uint64_t number(const JsonObject &o, const char *key) {
    const auto &v = o.at(key);
    need(v.is_number(), "MOE_DECODE_INTEGER_REQUIRED");
    uint64_t n = 0;
    const auto &token = v.as_number_token();
    const auto result = std::from_chars(token.data(), token.data() + token.size(), n);
    need(result.ec == std::errc{} && result.ptr == token.data() + token.size(),
         "MOE_DECODE_INTEGER_REQUIRED");
    return n;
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
    d.kernel_hardware = p.kernel_execution.hardware;
    return d;
}
std::string profile_sha(const DenseExecutionProfile &p) {
    return Core::sha256_content(dense_execution_profile_json(p));
}
void checked(const ContractResult &r) {
    if (!r.succeeded())
        throw std::runtime_error(r.errors.front().code);
}
struct Parsed {
    DenseExecutionProfile model;
    Runtime::ModelExecutionCall call;
    S1RuntimeRequest request;
    uint64_t start = 0, page = 0;
    std::vector<std::string> tp;
};
Parsed parse(const std::string &source) {
    need(source.size() <= 32ULL * 1024 * 1024, "MOE_DECODE_SOURCE_SIZE_LIMIT");
    const auto root = JsonParser(source).parse();
    const auto &o = root.as_object();
    fields(o, {"schema_version", "initial_state", "start_time_ps", "call", "tp_placement",
               "dense_execution", "kv_page_bytes", "trace_provenance", "routing"});
    need(text(o, "schema_version") == "tilesim.moe_decode_call.v1" &&
             text(o, "initial_state") == "resident_kv_idle_devices",
         "MOE_DECODE_SCHEMA_OR_STATE_UNSUPPORTED");
    Parsed q;
    q.model = parse_dense_execution_profile(o);
    const auto &p = q.model;
    validate_dense_execution_profile(p);
    need(!p.attention_window_tokens && p.moe_des.enabled && p.moe_des.routing_rule == "observed_tokens_v1" &&
             p.moe_des.execution_strategy == "per_expert_tiles_v1" &&
             p.moe_des.dense_ffn_layers.empty() && !p.moe_des.shared_expert_intermediate_size &&
             p.moe_des.expert_capacity_tokens == 0 && p.layers <= 2 && p.hidden_size <= 65536 &&
             p.moe_des.expert_devices.size() <= 4 && !p.attention_des.enabled &&
             !p.gemm_des.enabled && p.kernel_execution.operations.empty() &&
             p.device_performance_profile_json.empty() && p.device_placements.empty() &&
             p.pd_prefill_device.empty() && p.pd_decode_device.empty() &&
             !p.explicit_rank_execution,
         "MOE_DECODE_VARIANT_UNSUPPORTED");
    for (const auto &v : o.at("tp_placement").as_array()) {
        q.tp.push_back(v.as_string());
    }
    need(q.tp.size() == 1 && !q.tp[0].empty(), "MOE_DECODE_FRONT_TP1_REQUIRED");
    q.start = number(o, "start_time_ps");
    q.page = number(o, "kv_page_bytes");
    need(q.page == 16384, "MOE_DECODE_PAGE_INVALID");
    const auto &c = o.at("call").as_object();
    fields(c, {"call_id", "batch_id", "iteration_id", "data_owner_id", "prompt_tokens",
               "token_begin", "token_end"});
    auto &call = q.call;
    auto &request = q.request;
    request.request_id = text(c, "data_owner_id");
    request.model_id = p.model_id;
    request.prompt_tokens = number(c, "prompt_tokens");
    request.decode_tokens = 2;
    request.tp_degree = 1;
    request.participants = q.tp;
    request.moe_routing_mode = "offline_observed";
    need(request.prompt_tokens > 0 && request.prompt_tokens <= 64 &&
             number(c, "token_begin") == 1 && number(c, "token_end") == 2,
         "MOE_FIRST_DECODE_TOKEN_RANGE_REQUIRED");
    call.call_id = text(c, "call_id");
    call.batch_id = text(c, "batch_id");
    call.iteration_id = text(c, "iteration_id");
    call.phase = Runtime::ModelCallPhase::Decode;
    call.request_ids = {request.request_id};
    call.token_begin[request.request_id] = 1;
    call.token_end[request.request_id] = 2;
    call.moe_routing_mode = Runtime::MoeRoutingMode::OfflineObserved;
    call.observed_route_token_windows[request.request_id] = {1, 2};
    const auto &route = o.at("routing").as_object();
    fields(route, {"schema_version", "mode", "call_id", "data_owner_id", "phase", "token_begin",
                   "token_end", "layer_count", "top_k", "expert_assignments", "source_mode",
                   "source_id", "generation_path", "calibration_level", "allowed_claim_scope"});
    need(text(route, "schema_version") == "tilesim.moe_call_routing.v1" &&
             text(route, "mode") == "offline_observed" && text(route, "call_id") == call.call_id &&
             text(route, "data_owner_id") == request.request_id &&
             text(route, "phase") == "decode" && number(route, "token_begin") == 1 &&
             number(route, "token_end") == 2 && number(route, "layer_count") == p.layers &&
             number(route, "top_k") == p.moe_des.top_k,
         "MOE_DECODE_ROUTE_CALL_OR_WINDOW_MISMATCH");
    for (const auto &v : route.at("expert_assignments").as_array()) {
        need(v.is_number() && v.as_number() >= 0 &&
                 v.as_number() < static_cast<double>(p.moe_des.expert_devices.size()) &&
                 v.as_number() == static_cast<double>(static_cast<uint64_t>(v.as_number())),
             "MOE_DECODE_ROUTE_EXPERT_INVALID");
        call.observed_expert_assignments[request.request_id].push_back(
            static_cast<uint64_t>(v.as_number()));
    }
    need(call.observed_assignments_for(request.request_id).size() == p.layers * p.moe_des.top_k,
         "MOE_DECODE_ROUTE_LENGTH_INVALID");
    for (uint64_t layer = 0; layer < p.layers; ++layer) {
        std::set<uint64_t> experts;
        for (uint64_t k = 0; k < p.moe_des.top_k; ++k)
            need(experts.insert(observed_moe_expert(p, call, request, layer, 1, k)).second,
                 "MOE_DECODE_ROUTE_TOPK_DUPLICATE");
    }
    for (const auto *provenance : {&o.at("trace_provenance").as_object(), &route})
        need(text(*provenance, "source_mode") == "synthetic_trace" &&
                 text(*provenance, "calibration_level") == "uncalibrated" &&
                 text(*provenance, "allowed_claim_scope") == "exploratory" &&
                 !text(*provenance, "source_id").empty() &&
                 !text(*provenance, "generation_path").empty(),
             "MOE_DECODE_EVIDENCE_SCOPE_UNSUPPORTED");
    return q;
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
    need(s.size() % 2 == 0 && s.size() <= DenseArchive::Archive::limit,
         "MOE_DECODE_PAYLOAD_SIZE_INVALID");
    std::string out;
    const auto n = [](char c) {
        auto k = std::string("0123456789abcdef").find(c);
        need(k != std::string::npos, "MOE_DECODE_PAYLOAD_HEX_INVALID");
        return k;
    };
    for (size_t k = 0; k < s.size(); k += 2)
        out += static_cast<char>((n(s[k]) << 4) | n(s[k + 1]));
    return out;
}
template <class T> std::string envelope(T value, const char *schema) {
    DenseArchive::Archive a;
    a(value);
    return "{\"schema_version\":\"" + std::string(schema) + "\",\"build_fingerprint\":\"" +
           TILESIM_DENSE_ARCHIVE_LAYOUT + "\",\"payload_sha256\":\"" + Core::sha256_content(a.bytes) +
           "\",\"payload_hex\":\"" + hex(a.bytes) + "\"}";
}
template <class T> T load(const std::string &source, const char *schema) {
    need(source.size() <= DenseArchive::Archive::limit, "MOE_DECODE_PAYLOAD_SIZE_INVALID");
    const auto root = JsonParser(source).parse();
    const auto &o = root.as_object();
    fields(o, {"schema_version", "build_fingerprint", "payload_sha256", "payload_hex"});
    need(text(o, "schema_version") == schema &&
             text(o, "build_fingerprint") == TILESIM_DENSE_ARCHIVE_LAYOUT,
         "MOE_DECODE_EXPORT_VERSION_MISMATCH");
    auto bytes = unhex(text(o, "payload_hex"));
    need(Core::sha256_content(bytes) == text(o, "payload_sha256"),
         "MOE_DECODE_EXPORT_CHECKSUM_MISMATCH");
    T value;
    DenseArchive::Archive a(bytes);
    a(value);
    a.finish();
    return value;
}
} // namespace
void enable_moe_prefill_kv_write(DensePrefillBoundary &p) {
    enable_prefill_kv_write(p);
    std::set<std::string> sinks;
    for (const auto &i : p.resources.intents)
        sinks.insert(i.fragment.fragment_id);
    for (const auto &i : p.resources.intents)
        for (const auto &dep : i.fragment.dependency_fragment_ids)
            sinks.erase(dep);
    need(sinks.size() == 1, "MOE_PREFILL_KV_PRODUCER_TERMINAL_INVALID");
    p.resources.kv_write->fragment_id = *sinks.begin();
}
MoeResidentKVBoundary make_moe_resident_kv_boundary(const DensePrefillBoundary &producer,
                                                    const ResourceBoundaryExecutionResult &result,
                                                    const std::string &topology) {
    auto declared = producer;
    declared.resources.kv_write.reset();
    validate_moe_call_boundary(declared, topology);
    enable_moe_prefill_kv_write(declared);
    auto actual_program = producer.resources;
    DenseArchive::Archive actual, expected;
    actual(actual_program);
    expected(declared.resources);
    need(actual.bytes == expected.bytes &&
             result.input_sha256 == Core::sha256_content(actual.bytes) &&
             result.topology_sha256 == producer.topology_sha256,
         "MOE_PREFILL_PRODUCER_BINDING_MISMATCH");
    MoeResidentKVBoundary b;
    b.kv = make_dense_resident_kv_boundary(producer, result);
    const auto root = JsonParser(producer.source_json).parse();
    b.model_profile_sha256 = profile_sha(parse_dense_execution_profile(root.as_object()));
    b.producer_source_json = producer.source_json;
    b.producer_source_sha256 = producer.source_sha256;
    return b;
}
std::string export_moe_resident_kv_boundary(const MoeResidentKVBoundary &b) {
    return envelope(b, "tilesim.moe_resident_kv.v1");
}
MoeResidentKVBoundary import_moe_resident_kv_boundary(const std::string &source) {
    return load<MoeResidentKVBoundary>(source, "tilesim.moe_resident_kv.v1");
}
void validate_moe_decode_boundary(const MoeDecodeBoundary &b, const std::string &topology) {
    const auto &e = b.execution;
    const auto q = parse(e.source_json);
    const auto &p = q.model;
    const auto &r = q.request;
    const auto &kv = b.resident.kv;
    need(Core::sha256_content(e.source_json) == e.source_sha256 &&
             Core::sha256_file(topology) == e.topology_sha256,
         "MOE_DECODE_SOURCE_OR_TOPOLOGY_MISMATCH");
    auto expected_call = q.call, actual_call = e.call;
    DenseArchive::Archive a, c;
    a(expected_call);
    c(actual_call);
    need(a.bytes == c.bytes && e.tp_placement == q.tp, "MOE_DECODE_CALL_OR_ROUTE_MISMATCH");
    need(kv.model_id == p.model_id && kv.model_revision == p.model_revision &&
             b.resident.model_profile_sha256 == profile_sha(p) && kv.owner == r.request_id &&
             kv.pool == "tp_group" && kv.tp_placement == q.tp &&
             kv.context_tokens == r.prompt_tokens && !kv.producer_call_id.empty() &&
             kv.producer_call_id != e.call.call_id,
         "MOE_DECODE_RESIDENT_IDENTITY_OR_CONTEXT_MISMATCH");
    need(b.resident.producer_source_json.size() <= 32ULL * 1024 * 1024 &&
             Core::sha256_content(b.resident.producer_source_json) ==
                 b.resident.producer_source_sha256,
         "MOE_DECODE_PRODUCER_SOURCE_MISMATCH");
    const auto producer = JsonParser(b.resident.producer_source_json).parse();
    const auto &po = producer.as_object();
    need(profile_sha(parse_dense_execution_profile(po)) == b.resident.model_profile_sha256,
         "MOE_DECODE_PRODUCER_PROFILE_MISMATCH");
    const auto &calls = po.at("runtime_replay").as_object().at("calls").as_array();
    const auto &requests = po.at("requests").as_array();
    need(calls.size() == 1 && requests.size() == 1, "MOE_DECODE_PRODUCER_CALL_INVALID");
    const auto &pc = calls[0].as_object();
    const auto &pr = requests[0].as_object();
    need(text(pc, "call_id") == kv.producer_call_id && text(pc, "phase") == "prefill" &&
             text(pr, "request_id") == kv.owner && number(pr, "prompt_tokens") == kv.context_tokens,
         "MOE_DECODE_PRODUCER_CALL_INVALID");
    const auto &program = e.resources;
    need(program.name == e.call.call_id && program.entry == "execution" &&
             program.start == q.start && q.start >= kv.ready_time_ps &&
             program.initial_kv_state == kv.owner_state,
         "MOE_DECODE_START_OR_STATE_MISMATCH");
    Memory::KVCacheStateMachineConfig expected_kv;
    expected_kv.page_size_bytes = q.page;
    expected_kv.capacity_bytes = p.kv_capacity_bytes_per_rank;
    auto actual_kv = program.kv, initial_kv = kv.config;
    auto expected_device = device(p), actual_device = program.device;
    DenseArchive::Archive expected, actual, initial;
    expected(expected_kv, expected_device);
    actual(actual_kv, actual_device);
    initial(initial_kv, actual_device);
    need(expected.bytes == actual.bytes && expected.bytes == initial.bytes,
         "MOE_DECODE_RESOURCE_CONFIGURATION_MISMATCH");
    const auto before = kv.context_tokens * stride(p);
    need(program.kv_read && program.kv_read->owner == r.request_id &&
             program.kv_read->content == r.request_id && program.kv_read->pool == kv.pool &&
             program.kv_read->call_id == e.call.call_id && program.kv_read->bytes == before,
         "MOE_DECODE_READ_RANGE_INVALID");
    need(program.kv_write && program.kv_write->owner == r.request_id &&
             program.kv_write->content == r.request_id && program.kv_write->pool == kv.pool &&
             program.kv_write->call_id == e.call.call_id &&
             program.kv_write->bytes == before + stride(p),
         "MOE_DECODE_WRITE_RANGE_INVALID");
    S7Host owner(kv.config, expected_device);
    owner.load_resource_kv_state(kv.owner_state);
    checked(owner.validate_resource_kv_read(r.request_id, r.request_id, kv.pool, before, q.start,
                                            true));
    validate_moe_call_graph(p, e.call, r, program, topology);
    for (const auto &i : program.intents) {
        const auto &f = i.fragment;
        need((!i.device_task || i.device_task->ready_time_ps == q.start) &&
                 (!i.collective_operation || i.collective_operation->ready_time_ps == q.start) &&
                 (!i.kv_operation || i.kv_operation->event_time_ps == q.start),
             "MOE_DECODE_RESOURCE_READY_TIME_INVALID");
        need(f.batch_id == e.call.batch_id && f.iteration_id == e.call.iteration_id &&
                 f.data_begin_token == 1 && f.data_end_token == 2,
             "MOE_DECODE_FRAGMENT_LINEAGE_INVALID");
    }
}
MoeDecodeBoundary prepare_moe_decode_boundary(const std::string &source,
                                              const MoeResidentKVBoundary &resident,
                                              const std::string &topology) {
    const auto q = parse(source);
    const auto &p = q.model;
    MoeDecodeBoundary b;
    b.resident = resident;
    auto &e = b.execution;
    e.source_json = source;
    e.source_sha256 = Core::sha256_content(source);
    e.topology_sha256 = Core::sha256_file(topology);
    e.tp_placement = q.tp;
    e.call = q.call;
    auto &program = e.resources;
    program.name = e.call.call_id;
    program.entry = "execution";
    program.start = q.start;
    program.kv = resident.kv.config;
    program.device = device(p);
    program.initial_kv_state = resident.kv.owner_state;
    need(resident.kv.context_tokens == q.request.prompt_tokens &&
             resident.kv.config.page_size_bytes == q.page,
         "MOE_DECODE_RESIDENT_CONTEXT_OR_PAGE_MISMATCH");
    const auto bytes = resident.kv.context_tokens * stride(p);
    need(program.kv.page_size_bytes > 0 && bytes <= 9007199254740991ULL,
         "MOE_DECODE_KV_RANGE_INVALID");
    program.kv_read = ResourceKVRange{
        q.request.request_id, q.request.request_id, resident.kv.pool, "", e.call.call_id, bytes};
    std::map<std::string, S1RuntimeRequest> requests{{q.request.request_id, q.request}};
    std::map<std::string, uint64_t> allocated{
        {q.request.request_id,
         ((bytes + program.kv.page_size_bytes - 1) / program.kv.page_size_bytes) *
             program.kv.page_size_bytes}};
    program.intents =
        expand_offline_moe_call(p, e.call, requests, allocated, program.kv.page_size_bytes);
    std::set<std::string> sinks;
    for (auto &i : program.intents) {
        i.event_time_ps = q.start;
        i.fragment.batch_id = e.call.batch_id;
        i.fragment.iteration_id = e.call.iteration_id;
        i.fragment.data_begin_token = 1;
        i.fragment.data_end_token = 2;
        if (i.device_task)
            i.device_task->ready_time_ps = q.start;
        if (i.collective_operation)
            i.collective_operation->ready_time_ps = q.start;
        if (i.kv_operation)
            i.kv_operation->event_time_ps = q.start;
        sinks.insert(i.fragment.fragment_id);
    }
    for (const auto &i : program.intents)
        for (const auto &dep : i.fragment.dependency_fragment_ids)
            sinks.erase(dep);
    need(sinks.size() == 1, "MOE_DECODE_TERMINAL_INVALID");
    program.kv_write =
        ResourceKVRange{q.request.request_id, q.request.request_id, resident.kv.pool,
                        *sinks.begin(),       e.call.call_id,       bytes + stride(p)};
    validate_moe_decode_boundary(b, topology);
    return b;
}
std::string export_moe_decode_boundary(const MoeDecodeBoundary &b, const std::string &topology) {
    validate_moe_decode_boundary(b, topology);
    return envelope(b, "tilesim.moe_decode_fragments.v1");
}
MoeDecodeBoundary import_moe_decode_boundary(const std::string &source,
                                             const std::string &topology) {
    auto b = load<MoeDecodeBoundary>(source, "tilesim.moe_decode_fragments.v1");
    validate_moe_decode_boundary(b, topology);
    return b;
}
} // namespace TileSim::Core
