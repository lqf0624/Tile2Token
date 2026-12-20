#include "Core/MoeCallBoundary.h"
#include "Core/CalibrationProfileJson.h"
#include "Core/DenseModelExecution.h"
#include "Core/DenseStateArchive.h"
#include "Core/TextSupport.h"
#include "DenseArchiveBuildVersion.h"
#include "S0_Workload/WorkloadConverter.h"
#include "Core/Sha256.h"
#include <algorithm>
#include <functional>
#include <set>
#include <sstream>
#include <stdexcept>
namespace TileSim::Core {
namespace {
void need(bool b, const char *why) {
    if (!b)
        throw std::runtime_error(why);
}
S1RuntimeTrace load(const std::string &source) {
    need(source.size() <= 32ULL * 1024 * 1024, "MOE_SOURCE_SIZE_LIMIT");
    const auto root = JsonParser(source).parse();
    need(get_string(root.as_object(), "boundary_initial_state") == "idle",
         "MOE_IDLE_INITIAL_STATE_REQUIRED");
    ScopedInMemoryTextFile f(source);
    return Workload::WorkloadToRuntimeTraceConverter().convert(
        TraceLoader().load_s0_workload_trace(f.path()));
}
void scope(const S1RuntimeTrace &t) {
    const auto &p = t.dense_execution;
    validate_dense_execution_profile(p);
    need(!p.attention_window_tokens, "MOE_WINDOWED_BOUNDARY_UNSUPPORTED");
    need(p.moe_des.dense_ffn_layers.empty() && !p.moe_des.shared_expert_intermediate_size,
         "MOE_BOUNDARY_REQUIRES_ALL_ROUTED_FFN");
    validate_runtime_replay(t.runtime_replay);
    need(t.requests.size() == 1 && t.runtime_replay.calls.size() == 1 &&
             t.runtime_replay.calls[0].prefill,
         "MOE_SINGLE_PREFILL_REPLAY_REQUIRED");
    const auto &r = t.requests[0];
    const auto &c = t.runtime_replay.calls[0];
    need(r.arrival_time_ps == 0 && r.prompt_tokens > 0 && r.prompt_tokens <= 64 &&
             r.decode_tokens == 1 && r.tp_degree == 1 && r.participants.size() == 1 &&
             c.request_ids == std::vector<std::string>{r.request_id} &&
             c.token_begin.at(r.request_id) == 0 && c.token_end.at(r.request_id) == r.prompt_tokens,
         "MOE_FRESH_SINGLE_CALL_REQUIRED");
    need(p.moe_des.enabled && p.moe_des.routing_rule == "observed_tokens_v1" &&
             r.moe_routing_mode == "offline_observed" &&
             p.moe_des.execution_strategy == "per_expert_tiles_v1",
         "MOE_OFFLINE_OBSERVED_REQUIRED");
    need(p.layers <= 2 && p.moe_des.expert_devices.size() <= 4 &&
             p.moe_des.expert_capacity_tokens == 0 &&
             r.observed_expert_assignments.size() == p.layers * r.prompt_tokens * p.moe_des.top_k,
         "MOE_ROUTE_RANGE_INVALID");
    for (uint64_t layer = 0; layer < p.layers; ++layer)
        for (uint64_t token = 0; token < r.prompt_tokens; ++token) {
            std::set<uint64_t> unique;
            for (uint64_t k = 0; k < p.moe_des.top_k; ++k) {
                auto e = r.observed_expert_assignments[(layer * r.prompt_tokens + token) *
                                                           p.moe_des.top_k +
                                                       k];
                need(e < p.moe_des.expert_devices.size() && unique.insert(e).second,
                     "MOE_ROUTE_EXPERT_OR_TOPK_INVALID");
            }
        }
    need(!p.attention_des.enabled && !p.gemm_des.enabled && p.kernel_execution.operations.empty() &&
             p.device_performance_profile_json.empty() && p.device_placements.empty() &&
             p.pd_decode_device.empty() && p.pd_prefill_device.empty() &&
             !p.explicit_rank_execution && t.runtime_interruptions.empty() &&
             t.policy.runtime_prefill_service_ps == 0 && t.policy.runtime_decode_service_ps == 0 &&
             t.policy.runtime_prefill_dispatch_ps == 0 && t.policy.runtime_decode_dispatch_ps == 0 &&
             !t.policy.request_boundary_cost.enabled() &&
             t.policy.initial_kv_tokens == 0 && !r.automatic_prefix_cache &&
             r.prefix_reuse_tokens == 0,
         "MOE_BOUNDARY_VARIANT_UNSUPPORTED");
    need(t.trace_provenance.source_mode == TraceSourceMode::SyntheticTrace &&
             t.trace_provenance.allowed_claim_scope == AllowedClaimScope::Exploratory,
         "MOE_BOUNDARY_EVIDENCE_SCOPE_UNSUPPORTED");
}
std::string raw(DensePrefillBoundary p) {
    DenseArchive::Archive a;
    a(p);
    return a.bytes;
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
    need(s.size() % 2 == 0 && s.size() <= DenseArchive::Archive::limit, "MOE_EXPORT_SIZE_INVALID");
    std::string out;
    const auto val = [](char c) {
        const auto n = std::string("0123456789abcdef").find(c);
        need(n != std::string::npos, "MOE_EXPORT_HEX_INVALID");
        return n;
    };
    for (size_t n = 0; n < s.size(); n += 2)
        out += static_cast<char>((val(s[n]) << 4) | val(s[n + 1]));
    return out;
}
} // namespace
DensePrefillBoundary prepare_moe_call_boundary(const std::string &source,
                                               const std::string &topology) {
    auto t = load(source);
    scope(t);
    const auto &p = t.dense_execution;
    const auto &r = t.requests[0];
    const auto &c = t.runtime_replay.calls[0];
    DensePrefillBoundary b;
    b.source_json = source;
    b.source_sha256 = Core::sha256_content(source);
    b.topology_sha256 = Core::sha256_file(topology);
    b.tp_placement = r.participants;
    auto &call = b.call;
    call.call_id = c.call_id;
    call.batch_id = c.batch_id;
    call.iteration_id = c.iteration_id;
    call.phase = Runtime::ModelCallPhase::Prefill;
    call.request_ids = c.request_ids;
    call.token_begin = c.token_begin;
    call.token_end = c.token_end;
    call.moe_routing_mode = Runtime::MoeRoutingMode::OfflineObserved;
    call.observed_expert_assignments[r.request_id] = r.observed_expert_assignments;
    auto &program = b.resources;
    program.name = call.call_id;
    program.entry = "execution";
    program.kv.page_size_bytes = 16384;
    program.kv.capacity_bytes = p.kv_capacity_bytes_per_rank;
    program.device.profile_id = p.device_profile_id;
    program.device.peak_tflops = p.peak_tflops;
    program.device.memory_bandwidth_gbps = p.memory_bandwidth_GBps;
    program.device.launch_overhead_ps = p.launch_overhead_ps;
    program.device.kernel_efficiency = p.kernel_efficiency;
    program.device.kernel_hardware = p.kernel_execution.hardware;
    std::map<std::string, S1RuntimeRequest> sources{{r.request_id, r}};
    std::map<std::string, uint64_t> allocated;
    program.intents =
        expand_offline_moe_call(p, call, sources, allocated, program.kv.page_size_bytes);

    validate_moe_call_boundary(b, topology);
    return b;
}
std::vector<FragmentResourceIntent>
expand_offline_moe_call(const DenseExecutionProfile &p, const Runtime::ModelExecutionCall &call,
                        const std::map<std::string, S1RuntimeRequest> &requests,
                        std::map<std::string, uint64_t> &allocated, uint64_t page_bytes) {
    need(call.moe_routing_mode == Runtime::MoeRoutingMode::OfflineObserved,
         "MOE_OFFLINE_OBSERVED_REQUIRED");
    auto base = build_dense_execution(p, call, requests, allocated, page_bytes);
    std::vector<FragmentResourceIntent> experts;
    for (const auto &i : base)
        if (i.fragment.operation_kind.find("::moe_router") != std::string::npos) {
            auto expanded = build_moe_expert_des(p, call, requests, i.fragment);
            std::set<std::string> terminals;
            for (const auto &e : expanded)
                terminals.insert(e.fragment.fragment_id);
            for (const auto &e : expanded)
                for (const auto &d : e.fragment.dependency_fragment_ids)
                    terminals.erase(d);
            need(!terminals.empty(), "MOE_NO_TERMINAL_EXPERT");
            size_t successors = 0;
            for (auto &child : base)
                if (child.fragment.dependency_fragment_ids ==
                    std::vector<std::string>{i.fragment.fragment_id}) {
                    child.fragment.dependency_fragment_ids.assign(terminals.begin(),
                                                                  terminals.end());
                    ++successors;
                }
            need(successors == 1, "MOE_COMBINE_DEPENDENCY_INVALID");
            experts.insert(experts.end(), expanded.begin(), expanded.end());
        }
    base.insert(base.end(), experts.begin(), experts.end());
    for (auto &i : base) {
        i.expected_fragment_count_for_call = base.size();
        if (i.device_task && i.device_task->placement_id.empty())
            i.device_task->placement_id = requests.at(call.request_ids[0]).participants[0];
    }
    return base;
}
void validate_moe_call_boundary(const DensePrefillBoundary &b, const std::string &topology) {
    need(b.source_sha256 == Core::sha256_content(b.source_json) &&
             b.topology_sha256 == Core::sha256_file(topology),
         "MOE_BOUNDARY_SOURCE_OR_TOPOLOGY_MISMATCH");
    auto t = load(b.source_json);
    scope(t);
    const auto &p = t.dense_execution;
    const auto &r = t.requests[0];
    const auto &c = t.runtime_replay.calls[0];
    need(b.call.call_id == c.call_id && b.call.batch_id == c.batch_id &&
             b.call.iteration_id == c.iteration_id && b.call.request_ids == c.request_ids &&
             b.call.token_begin == c.token_begin && b.call.token_end == c.token_end &&
             b.call.phase == Runtime::ModelCallPhase::Prefill &&
             b.call.moe_routing_mode == Runtime::MoeRoutingMode::OfflineObserved &&
             b.call.observed_route_token_windows.empty() &&
             b.call.observed_assignments_for(r.request_id) == r.observed_expert_assignments &&
             b.tp_placement == r.participants,
         "MOE_BOUNDARY_CALL_OR_ROUTE_MISMATCH");
    need(b.resources.start == 0 && b.resources.entry == "execution" &&
             b.resources.name == c.call_id && b.resources.initial_kv_state.empty() &&
             !b.resources.kv_read && !b.resources.kv_write &&
             b.resources.kv.capacity_bytes == p.kv_capacity_bytes_per_rank &&
             b.resources.kv.page_size_bytes == 16384,
         "MOE_BOUNDARY_INITIAL_STATE_INVALID");
    S4::DeviceResourceProfile expected_device;
    expected_device.profile_id = p.device_profile_id;
    expected_device.peak_tflops = p.peak_tflops;
    expected_device.memory_bandwidth_gbps = p.memory_bandwidth_GBps;
    expected_device.launch_overhead_ps = p.launch_overhead_ps;
    expected_device.kernel_efficiency = p.kernel_efficiency;
    expected_device.kernel_hardware = p.kernel_execution.hardware;
    auto actual_device = b.resources.device;
    Memory::KVCacheStateMachineConfig expected_kv;
    expected_kv.capacity_bytes = p.kv_capacity_bytes_per_rank;
    expected_kv.page_size_bytes = 16384;
    auto actual_kv = b.resources.kv;
    DenseArchive::Archive expected_config, actual_config;
    expected_config(expected_device, expected_kv);
    actual_config(actual_device, actual_kv);
    need(expected_config.bytes == actual_config.bytes, "MOE_BOUNDARY_DEVICE_CONFIG_MISMATCH");
    validate_resource_boundary_program(b.resources, TraceLoader().load_topology_spec(topology));
    validate_moe_call_graph(p, b.call, r, b.resources, topology);
}
void validate_moe_call_graph(const DenseExecutionProfile &p,
                             const Runtime::ModelExecutionCall &call, const S1RuntimeRequest &r,
                             const ResourceBoundaryProgram &program, const std::string &topology) {
    validate_resource_boundary_program(program, TraceLoader().load_topology_spec(topology));
    std::map<std::string, const FragmentResourceIntent *> all;
    for (const auto &i : program.intents) {
        need(i.fragment.request_id == r.request_id &&
                 i.fragment.model_execution_call_id == call.call_id &&
                 i.event_time_ps == program.start,
             "MOE_FRAGMENT_SCOPE_INVALID");
        all.emplace(i.fragment.fragment_id, &i);
    }
    std::map<std::string, std::set<std::string>> memo;
    std::function<const std::set<std::string> &(const std::string &)> ancestors =
        [&](const std::string &id) -> const std::set<std::string> & {
        auto found = memo.find(id);
        if (found != memo.end())
            return found->second;
        std::set<std::string> deps;
        for (const auto &d : all.at(id)->fragment.dependency_fragment_ids) {
            deps.insert(d);
            const auto &parent = ancestors(d);
            deps.insert(parent.begin(), parent.end());
        }
        return memo.emplace(id, std::move(deps)).first->second;
    };
    for (uint64_t layer = 0; layer < p.layers; ++layer) {
        const FragmentResourceIntent *router = nullptr, *combine = nullptr;
        for (const auto &i : program.intents) {
            if (i.fragment.operation_kind == "layer_" + std::to_string(layer) + "::moe_router")
                router = &i;
            if (i.fragment.operation_kind == "layer_" + std::to_string(layer) + "::moe_combine")
                combine = &i;
        }
        need(router && combine, "MOE_ROUTER_OR_COMBINE_MISSING");
        std::set<std::tuple<uint64_t, uint64_t, size_t>> contributions, expected;
        for (uint64_t token = call.token_begin.at(r.request_id);
             token < call.token_end.at(r.request_id); ++token)
            for (uint64_t k = 0; k < p.moe_des.top_k; ++k) {
                const auto expert = observed_moe_expert(p, call, r, layer, token, k);
                const auto ranks = p.moe_des.expert_tp_groups.empty()
                                       ? 1
                                       : p.moe_des.expert_tp_groups[expert].size();
                for (size_t rank = 0; rank < ranks; ++rank)
                    expected.emplace(token, expert, rank);
            }
        for (const auto &i : program.intents) {
            const auto &f = i.fragment;
            if (f.fragment_id.find(router->fragment.fragment_id + "/expert") != 0)
                continue;
            need(f.data_request_id == r.request_id && f.model_execution_call_id == call.call_id &&
                     f.request_id == r.request_id && f.expert_assignments.size() == 1,
                 "MOE_CONTRIBUTION_OWNER_INVALID");
            const auto expert = f.expert_assignments[0];
            need(expert < p.moe_des.expert_devices.size(), "MOE_CONTRIBUTION_ROUTE_INVALID");
            const auto group = p.moe_des.expert_tp_groups.empty()
                                   ? std::vector<std::string>{p.moe_des.expert_devices[expert]}
                                   : p.moe_des.expert_tp_groups[expert];
            need(ancestors(f.fragment_id).count(router->fragment.fragment_id),
                 "MOE_ROUTER_DEPENDENCY_MISSING");
            for (auto token : f.data_token_indices) {
                need(token >= call.token_begin.at(r.request_id) &&
                         token < call.token_end.at(r.request_id),
                     "MOE_CONTRIBUTION_TOKEN_INVALID");
                bool routed = false;
                for (uint64_t k = 0; k < p.moe_des.top_k; ++k)
                    routed |= observed_moe_expert(p, call, r, layer, token, k) == expert;
                need(routed, "MOE_CONTRIBUTION_ROUTE_INVALID");
            }
            if (f.operation_kind.find("moe_gate_up") == 0 ||
                f.operation_kind.find("moe_activation_down") == 0) {
                need(i.device_task.has_value() &&
                         std::find(group.begin(), group.end(), i.device_task->placement_id) !=
                             group.end(),
                     "MOE_CONTRIBUTION_PLACEMENT_INVALID");
            }
            if (f.operation_kind.find("moe_activation_down") == 0 && group.size() > 1) {
                const auto cut = f.fragment_id.find("/moe_activation_down");
                const auto base = f.fragment_id.substr(0, cut);
                const auto reduce = all.find(base + "/moe_tp_reduce");
                need(reduce != all.end() && reduce->second->collective_operation &&
                         reduce->second->collective_operation->participants == group,
                     "MOE_TP_REDUCTION_MISSING_OR_INVALID");
                for (size_t rank = 0; rank < group.size(); ++rank)
                    need(ancestors(reduce->first)
                             .count(base + "/moe_activation_down/rank" + std::to_string(rank)),
                         "MOE_TP_PARTIAL_MISSING");
                if (group.front() != r.participants.front())
                    need(all.count(base + "/moe_return") &&
                             ancestors(base + "/moe_return").count(reduce->first),
                         "MOE_RETURN_BEFORE_REDUCTION");
            }
            if (i.collective_operation) {
                const auto expected_bytes =
                    f.data_token_indices.size() * p.hidden_size * p.element_bytes;
                need(i.collective_operation->message_bytes == expected_bytes,
                     "MOE_CONTRIBUTION_BYTES_INVALID");
            }
            if (f.operation_kind.find("moe_activation_down") == 0) {
                need(i.device_task.has_value(), "MOE_CONTRIBUTION_DEVICE_MISSING");
                const auto rank =
                    std::find(group.begin(), group.end(), i.device_task->placement_id);
                need(rank != group.end(), "MOE_CONTRIBUTION_PLACEMENT_INVALID");
                for (auto token : f.data_token_indices)
                    need(contributions.emplace(token, expert, rank - group.begin()).second,
                         "MOE_CONTRIBUTION_DUPLICATE");
            }
            if (f.operation_kind.find("moe_activation_down") == 0 ||
                f.operation_kind == "moe_tp_reduce" || f.operation_kind == "moe_return")
                need(ancestors(combine->fragment.fragment_id).count(f.fragment_id),
                     "MOE_COMBINE_EARLY_CONSUME");
        }
        need(contributions == expected, "MOE_CONTRIBUTION_MISSING");
    }
}
std::string export_moe_call_boundary(const DensePrefillBoundary &b, const std::string &topology) {
    validate_moe_call_boundary(b, topology);
    auto bytes = raw(b);
    return "{\"schema_version\":\"tilesim.moe_call_fragments.v1\",\"build_fingerprint\":\"" +
           std::string(TILESIM_DENSE_ARCHIVE_LAYOUT) + "\",\"payload_sha256\":\"" +
           Core::sha256_content(bytes) + "\",\"payload_hex\":\"" + hex(bytes) + "\"}";
}
DensePrefillBoundary import_moe_call_boundary(const std::string &source,
                                              const std::string &topology) {
    need(source.size() <= DenseArchive::Archive::limit, "MOE_EXPORT_SIZE_INVALID");
    const auto root = JsonParser(source).parse();
    const auto &o = root.as_object();
    need(o.size() == 4 && get_string(o, "schema_version") == "tilesim.moe_call_fragments.v1" &&
             get_string(o, "build_fingerprint") == TILESIM_DENSE_ARCHIVE_LAYOUT,
         "MOE_EXPORT_VERSION_INVALID");
    auto bytes = unhex(get_string(o, "payload_hex"));
    need(Core::sha256_content(bytes) == get_string(o, "payload_sha256"),
         "MOE_EXPORT_CHECKSUM_INVALID");
    DensePrefillBoundary b;
    DenseArchive::Archive a(bytes);
    a(b);
    a.finish();
    validate_moe_call_boundary(b, topology);
    return b;
}
std::string canonical_resource_execution(const S7ResourceSemanticReport &r) {
    JsonArray operations, network, feedback;
    for (const auto &op : r.operations)
        operations.push_back(
            JsonValue{JsonObject{{"id", JsonValue{op.contract.operation_id}},
                                 {"fragment", JsonValue{op.contract.fragment_id}},
                                 {"kind", JsonValue{op.operation_kind}},
                                 {"bytes", JsonValue{std::to_string(op.contract.bytes)}},
                                 {"start", JsonValue{std::to_string(op.start_time_ps)}},
                                 {"finish", JsonValue{std::to_string(op.completion_time_ps)}}}});
    for (const auto &f : r.fabric_timeline)
        network.push_back(
            JsonValue{JsonObject{{"id", JsonValue{f.phase_id}},
                                 {"bytes", JsonValue{f.resource_annotations.at("bytes")}},
                                 {"start", JsonValue{std::to_string(f.start_time_ps)}},
                                 {"finish", JsonValue{std::to_string(f.finish_time_ps)}}}});
    for (const auto &f : r.feedback)
        feedback.push_back(
            JsonValue{JsonObject{{"kind", JsonValue{to_string(f.kind)}},
                                 {"fragment", JsonValue{f.fragment_id}},
                                 {"call", JsonValue{f.model_execution_call_id}},
                                 {"time", JsonValue{std::to_string(f.event_time_ps)}}}});
    return profile_json(
        JsonValue{JsonObject{{"operations", JsonValue{operations}},
                             {"network", JsonValue{network}},
                             {"feedback", JsonValue{feedback}},
                             {"finish", JsonValue{std::to_string(r.completion_time_ps)}}}});
}
} // namespace TileSim::Core
