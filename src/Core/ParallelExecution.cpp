#include "Core/DenseModelExecution.h"
#include "Core/TextSupport.h"
#include "Core/TraceResourceEvents.h"
#include <algorithm>
#include <cmath>
#include <limits>
#include <set>
#include <sstream>
#include <stdexcept>
namespace TileSim::Core {
namespace {
void check(bool value, const std::string &why) {
    if (!value)
        throw std::runtime_error("PARALLEL_PLAN_INVALID: " + why);
}
uint64_t number(const JsonObject &o, const std::string &key, uint64_t minimum = 0) {
    const auto &v = o.at(key);
    check(v.is_number() && std::isfinite(v.as_number()) &&
              v.as_number() >= static_cast<double>(minimum) && v.as_number() <= 1048576 &&
              std::floor(v.as_number()) == v.as_number(),
          key);
    return uint64_t(v.as_number());
}
void keys(const JsonObject &o, const std::set<std::string> &required,
          const std::set<std::string> &optional = {}) {
    for (const auto &k : required)
        check(o.count(k), "missing " + k);
    for (const auto &[k, _] : o)
        check(required.count(k) || optional.count(k), "unknown " + k);
}
uint64_t exact(long double n) {
    check(n >= 0 && n <= 9007199254740991.L && std::isfinite(n), "exact byte/time budget exceeded");
    return uint64_t(std::ceil(n));
}
std::string pool(const ParallelReplica &r, const ParallelStage &s) {
    return parallel_group(r) + "/kv/" + s.stage_id;
}
uint64_t token_bytes(const DenseExecutionProfile &p, const ParallelStage &s) {
    return p.kv_group_token_bytes(s.tp_devices.size(), s.layer_end - s.layer_begin);
}
size_t stage_index(const ParallelReplica &r, const std::string &op) {
    const auto transfer = op.find("|::pp_transfer_");
    if (transfer != std::string::npos) {
        const auto index = std::stoull(op.substr(transfer + 15));
        check(index < r.stages.size(), "pipeline transfer stage missing");
        return static_cast<size_t>(index);
    }
    auto at = op.find("layer_");
    if (at != std::string::npos) {
        at += 6;
        const auto end = op.find_first_not_of("0123456789", at);
        check(end != at, "bad layer identity");
        const auto layer = std::stoull(op.substr(at, end - at));
        for (size_t i = 0; i < r.stages.size(); ++i)
            if (layer >= r.stages[i].layer_begin && layer < r.stages[i].layer_end)
                return i;
        throw std::runtime_error("PARALLEL_LAYER_OUT_OF_RANGE");
    }
    return op.find("final_norm") != std::string::npos ||
                   op.find("logits_gather") != std::string::npos ||
                   op.find("sampling") != std::string::npos
               ? r.stages.size() - 1
               : 0;
}
bool valid_name(const std::string &id) {
    return !id.empty() && id.size() <= 128 &&
           id.find_first_not_of(
               "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-.") ==
               std::string::npos;
}
void strings(std::ostream &out, const std::vector<std::string> &ids) {
    out << '[';
    for (size_t i = 0; i < ids.size(); ++i) {
        if (i)
            out << ',';
        out << '"' << escape_json_string(ids[i]) << '"';
    }
    out << ']';
}
} // namespace
ParallelExecutionPlan parse_parallel_plan(const JsonObject &o) {
    keys(o, {"schema_version", "routing_policy", "max_inflight_microbatches", "replicas"},
         {"kv_page_tokens"});
    ParallelExecutionPlan p;
    p.schema_version = get_string(o, "schema_version");
    check(p.schema_version == "tilesim.parallel-execution.v1", "schema version required");
    p.routing_policy = get_string(o, "routing_policy");
    p.max_inflight_microbatches = number(o, "max_inflight_microbatches", 1);
    if (o.count("kv_page_tokens"))
        p.kv_page_tokens = number(o, "kv_page_tokens", 1);
    check(o.at("replicas").is_array() && o.at("replicas").as_array().size() <= 32, "replica list");
    for (const auto &v : o.at("replicas").as_array()) {
        const auto &r = v.as_object();
        keys(r, {"replica_id", "stages"});
        ParallelReplica replica;
        replica.replica_id = get_string(r, "replica_id");
        check(r.at("stages").is_array() && r.at("stages").as_array().size() <= 32, "stage list");
        for (const auto &x : r.at("stages").as_array()) {
            const auto &row = x.as_object();
            keys(row, {"stage_id", "layer_begin", "layer_end", "tp_devices"},
                 {"expert_tp_groups", "decode_tp_devices"});
            ParallelStage stage;
            stage.stage_id = get_string(row, "stage_id");
            stage.layer_begin = number(row, "layer_begin");
            stage.layer_end = number(row, "layer_end", 1);
            stage.tp_devices = get_string_array(row, "tp_devices");
            if (row.count("decode_tp_devices"))
                stage.decode_tp_devices = get_string_array(row, "decode_tp_devices");
            if (row.count("expert_tp_groups"))
                for (const auto &g : row.at("expert_tp_groups").as_array()) {
                    std::vector<std::string> ids;
                    for (const auto &id : g.as_array())
                        ids.push_back(id.as_string());
                    stage.expert_tp_groups.push_back(std::move(ids));
                }
            replica.stages.push_back(std::move(stage));
        }
        p.replicas.push_back(std::move(replica));
    }
    return p;
}
std::string parallel_plan_json(const ParallelExecutionPlan &p) {
    std::ostringstream o;
    o << "{\"schema_version\":\"" << escape_json_string(p.schema_version)
      << "\",\"routing_policy\":\"" << escape_json_string(p.routing_policy)
      << "\",\"max_inflight_microbatches\":" << p.max_inflight_microbatches;
    if (p.kv_page_tokens)
        o << ",\"kv_page_tokens\":" << p.kv_page_tokens;
    o << ",\"replicas\":[";
    for (size_t r = 0; r < p.replicas.size(); ++r) {
        if (r)
            o << ',';
        const auto &rep = p.replicas[r];
        o << "{\"replica_id\":\"" << escape_json_string(rep.replica_id) << "\",\"stages\":[";
        for (size_t s = 0; s < rep.stages.size(); ++s) {
            if (s)
                o << ',';
            const auto &stage = rep.stages[s];
            o << "{\"stage_id\":\"" << escape_json_string(stage.stage_id)
              << "\",\"layer_begin\":" << stage.layer_begin << ",\"layer_end\":" << stage.layer_end
              << ",\"tp_devices\":";
            strings(o, stage.tp_devices);
            if (!stage.decode_tp_devices.empty()) {
                o << ",\"decode_tp_devices\":";
                strings(o, stage.decode_tp_devices);
            }
            if (!stage.expert_tp_groups.empty()) {
                o << ",\"expert_tp_groups\":[";
                for (size_t g = 0; g < stage.expert_tp_groups.size(); ++g) {
                    if (g)
                        o << ',';
                    strings(o, stage.expert_tp_groups[g]);
                }
                o << ']';
            }
            o << '}';
        }
        o << "]}";
    }
    o << "]}";
    return o.str();
}
void validate_parallel_plan(const DenseExecutionProfile &p) {
    if (!p.parallel_plan.enabled())
        return;
    const auto &plan = p.parallel_plan;
    check(plan.schema_version == "tilesim.parallel-execution.v1" &&
              plan.routing_policy == "round_robin" && !plan.replicas.empty() &&
              plan.replicas.size() <= 32 && plan.max_inflight_microbatches > 0 &&
              plan.max_inflight_microbatches <= 64,
          "schema/routing/window");
    check(p.explicit_rank_execution && p.pd_prefill_device.empty() && p.pd_decode_devices.empty() &&
              p.tilelang_kernels.empty() && !p.attention_des.enabled,
          "parallel generated path conflicts with external/PD/legacy detailed partition ownership");
    check(!p.moe_des.enabled || p.moe_des.execution_strategy != "vllm06_fused_tp1_v1",
          "parallel MoE requires explicit or rank-grouped expert execution");
    const auto count = plan.replicas.front().stages.size();
    check(count > 0 && count <= 32, "stage count");
    // Group barriers are local to one stage. PD and PP require separate
    // handoff dependencies and cannot share this release frontier.
    if (p.gemm_des.enabled)
        check(count == 1 && p.device_placements.empty(),
              "grouped GEMM requires homogeneous single-stage TP replicas");
    size_t tp = 0;
    std::set<std::string> ids;
    for (const auto &r : plan.replicas) {
        check(valid_name(r.replica_id) && ids.insert(r.replica_id).second &&
                  r.stages.size() == count,
              "replica identity/partition mismatch");
        uint64_t next = 0;
        std::set<std::string> stages;
        for (size_t i = 0; i < r.stages.size(); ++i) {
            const auto &s = r.stages[i];
            check(valid_name(s.stage_id) && stages.insert(s.stage_id).second &&
                      s.layer_begin == next && s.layer_end > s.layer_begin &&
                      s.layer_end <= p.layers,
                  "contiguous layer coverage");
            next = s.layer_end;
            if (!tp)
                tp = s.tp_devices.size();
            check(tp > 0 && tp <= 16 && s.tp_devices.size() == tp &&
                      std::set<std::string>(s.tp_devices.begin(), s.tp_devices.end()).size() == tp,
                  "uniform unique TP groups");
            if (plan.kv_page_tokens)
                check(parallel_kv_page_bytes(p, s) ==
                        parallel_kv_page_bytes(p, plan.replicas.front().stages.front()),
                      "shared KV page size requires equal per-stage token geometry");
            check(std::all_of(s.tp_devices.begin(), s.tp_devices.end(),
                              [](const auto &x) { return !x.empty(); }),
                  "empty device");
            check(!p.gemm_des.enabled || s.decode_tp_devices.empty(),
                  "grouped GEMM requires co-located prefill and decode ranks");
            check(s.decode_tp_devices.empty() ==
                      plan.replicas.front().stages.front().decode_tp_devices.empty(),
                  "PD placement coverage");
            if (!s.decode_tp_devices.empty()) {
                check(s.decode_tp_devices.size() == tp &&
                          std::set<std::string>(s.decode_tp_devices.begin(),
                                                s.decode_tp_devices.end())
                                  .size() == tp,
                      "PD TP geometry");
                for (const auto &id : s.decode_tp_devices)
                    check(!id.empty() && std::find(s.tp_devices.begin(), s.tp_devices.end(), id) ==
                                             s.tp_devices.end(),
                          "PD source/destination overlap");
            }
            check(s.layer_begin == plan.replicas.front().stages[i].layer_begin &&
                      s.layer_end == plan.replicas.front().stages[i].layer_end,
                  "replica layer partition mismatch");
            for (uint64_t layer = s.layer_begin; layer < s.layer_end; ++layer)
                check(p.moe_des.non_routed_ffn_width(layer) % tp == 0, "FFN width must shard evenly");
            check(p.moe_des.enabled ? s.expert_tp_groups.size() == p.moe_des.expert_devices.size()
                                    : s.expert_tp_groups.empty(),
                  "expert coverage");
            for (size_t e = 0; e < s.expert_tp_groups.size(); ++e) {
                const auto &g = s.expert_tp_groups[e];
                check(g.size() == (p.moe_des.expert_tp_groups.empty()
                                       ? 1
                                       : p.moe_des.expert_tp_groups.at(e).size()),
                      "expert TP geometry must match declared expert model");
                check(!g.empty() && g.size() <= 8 &&
                          std::set<std::string>(g.begin(), g.end()).size() == g.size() &&
                          p.intermediate_size % g.size() == 0 &&
                          std::all_of(g.begin(), g.end(), [](const auto &x) { return !x.empty(); }),
                      "expert TP group");
            }
        }
        check(next == p.layers, "layers missing");
    }
    check(p.attention_heads % tp == 0 && (p.mla.enabled() || p.kv_heads % tp == 0) && p.intermediate_size % tp == 0 &&
              p.vocab_size % tp == 0,
          "TP geometry");
}
std::string parallel_group(const ParallelReplica &r) {
    return "parallel::" + r.replica_id;
}
const ParallelReplica &parallel_replica(const DenseExecutionProfile &p, const S1RuntimeRequest &r) {
    for (const auto &replica : p.parallel_plan.replicas)
        if (parallel_group(replica) == r.placement_group_id)
            return replica;
    throw std::runtime_error("PARALLEL_REQUEST_REPLICA_MISSING");
}
const ParallelStage &parallel_stage(const DenseExecutionProfile &p, const S1RuntimeRequest &r,
                                    const std::string &op) {
    const auto &rep = parallel_replica(p, r);
    return rep.stages.at(stage_index(rep, op));
}
bool parallel_pd_enabled(const DenseExecutionProfile &p) {
    return p.parallel_plan.enabled() &&
           !p.parallel_plan.replicas.front().stages.front().decode_tp_devices.empty();
}
uint64_t parallel_stage_token_bytes(const DenseExecutionProfile &p, const ParallelStage &s) {
    return token_bytes(p, s) / s.tp_devices.size();
}
uint64_t parallel_kv_page_bytes(const DenseExecutionProfile &p, const ParallelStage &s) {
    if (!p.parallel_plan.kv_page_tokens)
        return 16384;
    const auto bytes = exact(static_cast<long double>(parallel_stage_token_bytes(p, s)) *
                             p.parallel_plan.kv_page_tokens);
    check(bytes && bytes <= p.kv_capacity_bytes_per_rank, "engine KV page exceeds rank capacity");
    return bytes;
}
std::string parallel_kv_pool(const ParallelReplica &r, const ParallelStage &s, size_t rank,
                             bool decode) {
    return pool(r, s) + (decode ? "/decode/rank" : "/rank") + std::to_string(rank);
}
Memory::KVPlacementRef parallel_kv_placement(const DenseExecutionProfile &p,
                                             const ParallelReplica &r, const ParallelStage &s,
                                             size_t rank, bool decode) {
    const auto &id = (decode ? s.decode_tp_devices : s.tp_devices).at(rank);
    const auto profile = p.device_placements.find(id);
    return {id, id, parallel_kv_pool(r, s, rank, decode),
            profile == p.device_placements.end() ? p.device_profile_id
                                                 : profile->second.profile_id};
}
std::map<std::string, uint64_t> parallel_pool_capacities(const DenseExecutionProfile &p) {
    std::map<std::string, uint64_t> out;
    for (const auto &r : p.parallel_plan.replicas)
        for (const auto &s : r.stages)
            for (size_t rank = 0; rank < s.tp_devices.size(); ++rank) {
                out.emplace(parallel_kv_pool(r, s, rank), p.kv_capacity_bytes_per_rank);
                if (!s.decode_tp_devices.empty())
                    out.emplace(parallel_kv_pool(r, s, rank, true), p.kv_capacity_bytes_per_rank);
            }
    return out;
}
std::map<std::string, uint64_t> parallel_group_token_capacities(const DenseExecutionProfile &p) {
    std::map<std::string, uint64_t> out;
    for (const auto &r : p.parallel_plan.replicas) {
        uint64_t cap = UINT64_MAX;
        for (const auto &s : r.stages) {
            const auto page = parallel_kv_page_bytes(p, s) * s.tp_devices.size();
            const auto bytes =
                exact(static_cast<long double>(p.kv_capacity_bytes_per_rank) * s.tp_devices.size());
            cap = std::min(cap, (bytes / page * page) / token_bytes(p, s));
        }
        out.emplace(parallel_group(r), cap);
    }
    return out;
}
uint64_t parallel_reservation_tokens(const DenseExecutionProfile &p, const S1RuntimeRequest &r) {
    const auto &rep = parallel_replica(p, r);
    uint64_t tokens = r.kv_tokens;
    for (const auto &s : rep.stages) {
        const auto per = token_bytes(p, s), page = parallel_kv_page_bytes(p, s) * s.tp_devices.size(),
                   bytes =
                       exact(static_cast<long double>(r.prompt_tokens + r.decode_tokens - 1) * per);
        const auto rounded = (bytes + page - 1) / page * page;
        tokens = std::max(tokens, (rounded + per - 1) / per);
    }
    return tokens;
}
void validate_parallel_memory(const DenseExecutionProfile &p, const Fabric::TopologySpec &top,
                              const std::map<std::string, uint64_t> &scratch) {
    std::set<std::string> known;
    for (const auto &d : top.devices)
        if (d.device_type == "GPU")
            known.insert(d.device_id);
    std::map<std::string, long double> occupied;
    const long double h = p.hidden_size, f = p.intermediate_size, b = p.element_bytes;
    for (const auto &r : p.parallel_plan.replicas)
        for (size_t i = 0; i < r.stages.size(); ++i) {
            const auto &s = r.stages[i];
            const auto layers = s.layer_end - s.layer_begin;
            const auto routed_layers = p.moe_des.enabled
                ? p.moe_des.routed_layers_before(s.layer_end) - p.moe_des.routed_layers_before(s.layer_begin)
                : 0;
            long double local_ffn_width = 0;
            for (uint64_t layer = s.layer_begin; layer < s.layer_end; ++layer)
                local_ffn_width += p.moe_des.enabled ? p.moe_des.non_routed_ffn_width(layer) : f;
            const long double tp = s.tp_devices.size();
            auto devices = s.tp_devices;
            devices.insert(devices.end(), s.decode_tp_devices.begin(), s.decode_tp_devices.end());
            for (const auto &id : devices) {
                check(known.count(id), "TP device not in topology");
                occupied[id] += (static_cast<long double>(p.attention_weight_elements(s.tp_devices.size())) * layers +
                                 3 * h * local_ffn_width) *
                                    b / tp +
                                p.kv_capacity_bytes_per_rank;
                occupied[id] += (i == 0 ? h * p.vocab_size * b / tp : 0) +
                                (i + 1 == r.stages.size() ? h * p.vocab_size * b / tp : 0);
                if (p.gemm_des.enabled)
                    occupied[id] += (static_cast<long double>(p.gemm_des.output_buffer_bytes) +
                                     p.gemm_des.input_buffer_bytes) *
                                    p.parallel_plan.max_inflight_microbatches;
                if (routed_layers)
                    occupied[id] +=
                        p.moe_des.buffer_capacity_bytes * p.parallel_plan.max_inflight_microbatches;
            }
            if (routed_layers) {
                occupied[s.tp_devices.front()] += h * p.moe_des.expert_devices.size() * routed_layers * b;
                if (!s.decode_tp_devices.empty())
                    occupied[s.decode_tp_devices.front()] +=
                        h * p.moe_des.expert_devices.size() * routed_layers * b;
                std::set<std::string> grouped_buffers(devices.begin(), devices.end());
                for (const auto &g : s.expert_tp_groups)
                    for (const auto &id : g) {
                        check(known.count(id), "expert device not in topology");
                        const auto shard = p.intermediate_size / g.size();
                        const auto &quant = p.moe_des.fp8_experts;
                        occupied[id] += static_cast<long double>(routed_layers) *
                                            (quant.weight_bytes(2 * shard, p.hidden_size, p.element_bytes) +
                                             quant.weight_bytes(p.hidden_size, shard, p.element_bytes));
                        if (p.moe_des.execution_strategy != "rank_grouped_v1" ||
                            grouped_buffers.insert(id).second)
                            occupied[id] += p.moe_des.buffer_capacity_bytes *
                                            p.parallel_plan.max_inflight_microbatches;
                    }
            }
        }
    for (const auto &[id, bytes] : scratch)
        occupied[id] += bytes;
    for (const auto &[id, bytes] : occupied)
        check(bytes <= placement_memory_bytes(p, id),
              "weights, stage KV and in-flight buffers exceed " + id);
}
DenseExecutionProfile parallel_moe_profile(const DenseExecutionProfile &p, const ParallelStage &s) {
    auto local = p;
    local.moe_des.expert_devices.clear();
    local.moe_des.expert_tp_groups = s.expert_tp_groups;
    for (const auto &g : s.expert_tp_groups)
        local.moe_des.expert_devices.push_back(g.front());
    return local;
}
ParallelExpansionBound parallel_expansion_bound(const DenseExecutionProfile &p,
                                                const S1RuntimeRequest &request,
                                                size_t request_count, size_t combine_count) {
    const auto &rep = parallel_replica(p, request);
    check(!rep.stages.empty() && !request.participants.empty(),
          "expansion requires ranks and stages");
    long double ranks = 0;
    for (const auto &stage : rep.stages)
        ranks += static_cast<long double>(stage.tp_devices.size());
    const long double kv = ranks * static_cast<long double>(request_count);
    const long double transfers =
        static_cast<long double>(rep.stages.size() - 1) *
            static_cast<long double>(request.participants.size()) +
        (p.moe_des.enabled ? static_cast<long double>(combine_count) *
                                 static_cast<long double>(request.participants.size() - 1)
                           : 0.L);
    if (kv + transfers > 10000000.L)
        throw std::runtime_error("DENSE_EVENT_BUDGET_EXCEEDED: parallel expansion");
    return {static_cast<uint64_t>(kv), static_cast<uint64_t>(transfers),
            static_cast<uint64_t>(kv + transfers)};
}
std::vector<FragmentResourceIntent>
expand_parallel_execution(const DenseExecutionProfile &p, const Runtime::ModelExecutionCall &call,
                          const std::map<std::string, S1RuntimeRequest> &requests,
                          std::map<std::string, uint64_t> &allocated,
                          const std::vector<FragmentResourceIntent> &input,
                          const TraceKvEvents *trace_kv) {
    const auto &request = requests.at(call.request_ids.front());
    const auto &rep = parallel_replica(p, request);
    const auto &original = request.participants;
    uint64_t rows = 0;
    for (const auto &id : call.request_ids) {
        check(parallel_replica(p, requests.at(id)).replica_id == rep.replica_id,
              "mixed replica call");
        rows += call.token_end.at(id) - call.token_begin.at(id);
    }
    std::vector<FragmentResourceIntent> expanded;
    std::map<std::string, std::vector<std::string>> kv_ids, request_kv_ids;
    std::map<std::string, size_t> owner_stage;
    // Physical stage growth is derived for EVERY call, not only when the old
    // whole-model allocation crosses its own page boundary. Unequal PP partitions
    // have different boundaries and must never inherit that unrelated rounding.
    for (const auto &id : call.request_ids) {
        const auto &r = requests.at(id);
        const auto context = call.is_prefill(id)
                                 ? call.token_end.at(id)
                                 : r.prompt_tokens + call.token_begin.at(id);
        auto &ids = request_kv_ids[id];
        const auto key = std::to_string(id.size()) + ":" + id;
        for (size_t i = 0; i < rep.stages.size(); ++i) {
            const auto &stage = rep.stages[i];
            const bool decode =
                parallel_pd_enabled(p) && call.phase != Runtime::ModelCallPhase::Prefill;
            for (size_t rank = 0; rank < stage.tp_devices.size(); ++rank) {
                const auto name = parallel_kv_pool(rep, stage, rank, decode);
                const auto page = parallel_kv_page_bytes(p, stage);
                auto bytes =
                    exact(static_cast<long double>(context) * parallel_stage_token_bytes(p, stage));
                if (trace_kv) {
                    const PartitionWindowKey window{id,
                                                    call.is_prefill(id),
                                                    call.token_begin.at(id), call.token_end.at(id)};
                    const auto total = trace_kv->required_resident_bytes.at(window);
                    // KV trace demand is model-wide logical residency. Distribute
                    // across layer ranges, then round each physical stage pool.
                    bytes = std::max(bytes, exact(static_cast<long double>(total) *
                                                  (stage.layer_end - stage.layer_begin) / p.layers /
                                                  stage.tp_devices.size()));
                }
                const auto rounded = (bytes + page - 1) / page * page;
                auto pool = key;
                pool += "::pool::";
                pool += name;
                auto &used = allocated[pool];
                if (rounded <= used)
                    continue;
                FragmentResourceIntent copy;
                copy.fragment = input.front().fragment;
                auto &f = copy.fragment;
                f.fragment_id = call.call_id + "::physical_kv::" + key + "::pp" +
                                std::to_string(i) + "/rank" + std::to_string(rank);
                f.request_id = id;
                f.data_request_id = id;
                f.data_begin_token = call.token_begin.at(id);
                f.data_end_token = call.token_end.at(id);
                f.local_partition_id = "physical_kv_pp" + std::to_string(i);
                f.operation_kind = "kv_stage_grow";
                f.modeling_granularity = "cache_page";
                f.dependency_fragment_ids.clear();
                if (!ids.empty())
                    f.dependency_fragment_ids.push_back(ids.back());
                auto &op = copy.kv_operation.emplace();
                op.operation_id = f.fragment_id + "::kv";
                op.fragment_id = f.fragment_id;
                op.model_execution_call_id = call.call_id;
                op.request_id = id;
                op.kind = used ? Memory::KVOperationKind::Grow : Memory::KVOperationKind::Allocate;
                op.schema_version = "tilesim.kv-cache.operation.v2";
                op.destination = parallel_kv_placement(p, rep, stage, rank, decode);
                op.content_key = id;
                op.bytes = rounded - used;
                op.destination_pool = name;
                op.data_ready = false;
                used = rounded;
                ids.push_back(f.fragment_id);
                owner_stage[f.fragment_id] = 0;
                expanded.push_back(std::move(copy));
            }
        }
    }
    for (const auto &item : input) {
        if (item.kv_operation) {
            kv_ids[item.fragment.fragment_id] = request_kv_ids[item.fragment.request_id];
            continue;
        }
        auto v = item;
        const auto i = stage_index(rep, v.fragment.operation_kind + "|" +
                                            v.fragment.fragment_id.substr(call.call_id.size()));
        const auto &stage = rep.stages[i];
        owner_stage[v.fragment.fragment_id] = i;
        const auto &active_devices =
            parallel_pd_enabled(p) && call.phase != Runtime::ModelCallPhase::Prefill
                ? stage.decode_tp_devices
                : stage.tp_devices;
        if (v.device_task) {
            auto &t = *v.device_task;
            auto it = std::find(original.begin(), original.end(), t.placement_id);
            const size_t rank = t.placement_id.empty() ? 0 : std::distance(original.begin(), it);
            check(rank < original.size(), "unmapped base rank");
            t.placement_id = active_devices.at(rank);
            t.tensor_parallel_degree = original.size();
        }
        if (v.collective_operation) {
            for (auto &id : v.collective_operation->participants) {
                auto it = std::find(original.begin(), original.end(), id);
                check(it != original.end(), "unmapped collective rank");
                id = active_devices.at(std::distance(original.begin(), it));
            }
        }
        for (auto &output : v.buffer_outputs)
            output.pool_id =
                parallel_group(rep) + "/buffer/" + stage.stage_id + "/" + output.pool_id;
        for (const auto &[_, ids] : request_kv_ids)
            v.fragment.dependency_fragment_ids.insert(v.fragment.dependency_fragment_ids.end(),
                                                      ids.begin(), ids.end());
        v.fragment.partition_reference += "/" + rep.replica_id + "/" + stage.stage_id;
        expanded.push_back(std::move(v));
    }
    for (auto &v : expanded)
        for (auto *deps :
             {&v.fragment.dependency_fragment_ids, &v.scheduling_dependency_fragment_ids}) {
            std::vector<std::string> rewritten;
            for (const auto &id : *deps) {
                auto it = kv_ids.find(id);
                if (it == kv_ids.end())
                    rewritten.push_back(id);
                else
                    rewritten.insert(rewritten.end(), it->second.begin(), it->second.end());
            }
            std::vector<std::string> unique;
            for (const auto &value : rewritten)
                if (std::find(unique.begin(), unique.end(), value) == unique.end())
                    unique.push_back(value);
            *deps = std::move(unique);
        }
    // Replicated activations after expert combination must reach each dense TP rank.
    if (p.moe_des.enabled && original.size() > 1) {
        std::vector<FragmentResourceIntent> out;
        std::map<std::string, std::vector<std::string>> broadcasts;
        for (auto v : expanded) {
            for (auto *deps :
                 {&v.fragment.dependency_fragment_ids, &v.scheduling_dependency_fragment_ids}) {
                std::vector<std::string> next;
                for (const auto &id : *deps) {
                    auto it = broadcasts.find(id);
                    if (it == broadcasts.end())
                        next.push_back(id);
                    else
                        next.insert(next.end(), it->second.begin(), it->second.end());
                }
                *deps = std::move(next);
            }
            const auto id = v.fragment.fragment_id;
            out.push_back(v);
            if (v.fragment.operation_kind.find("::moe_combine") == std::string::npos)
                continue;
            const auto i = owner_stage.at(id);
            const auto &stage = rep.stages[i];
            for (size_t rank = 1; rank < original.size(); ++rank) {
                auto transfer = v;
                transfer.device_task.reset();
                transfer.fragment.fragment_id = id + "/replicate" + std::to_string(rank);
                transfer.fragment.operation_kind = "moe_tp_replicate";
                transfer.fragment.dependency_fragment_ids = {id};
                transfer.scheduling_dependency_fragment_ids.clear();
                auto &op = transfer.collective_operation.emplace();
                op.collective_id = transfer.fragment.fragment_id + "::collective";
                op.request_id = v.fragment.request_id;
                op.fragment_id = transfer.fragment.fragment_id;
                op.model_execution_call_id = call.call_id;
                op.collective_type = "sendrecv";
                op.participants = {
                    (parallel_pd_enabled(p) && call.phase != Runtime::ModelCallPhase::Prefill
                         ? stage.decode_tp_devices
                         : stage.tp_devices)
                        .front(),
                    (parallel_pd_enabled(p) && call.phase != Runtime::ModelCallPhase::Prefill
                         ? stage.decode_tp_devices
                         : stage.tp_devices)[rank]};
                op.message_bytes =
                    exact(static_cast<long double>(rows) * p.hidden_size * p.element_bytes);
                owner_stage[transfer.fragment.fragment_id] = i;
                broadcasts[id].push_back(transfer.fragment.fragment_id);
                out.push_back(std::move(transfer));
            }
        }
        expanded = std::move(out);
    }
    std::vector<std::set<std::string>> terminals(rep.stages.size());
    for (const auto &v : expanded)
        if (!v.kv_operation)
            terminals[owner_stage.at(v.fragment.fragment_id)].insert(v.fragment.fragment_id);
    for (const auto &v : expanded)
        for (const auto *deps :
             {&v.fragment.dependency_fragment_ids, &v.scheduling_dependency_fragment_ids})
            for (const auto &id : *deps)
                if (owner_stage.at(id) == owner_stage.at(v.fragment.fragment_id))
                    terminals[owner_stage.at(id)].erase(id);
    std::vector<FragmentResourceIntent> result;
    std::map<size_t, std::vector<std::string>> handoffs;
    for (auto v : expanded) {
        const auto stage = owner_stage.at(v.fragment.fragment_id);
        if (stage > 0 && !v.kv_operation && !handoffs.count(stage)) {
            for (size_t rank = 0; rank < original.size(); ++rank) {
                FragmentResourceIntent t;
                t.fragment = v.fragment;
                t.fragment.fragment_id = call.call_id + "::pp_transfer_" + std::to_string(stage) +
                                         "_rank" + std::to_string(rank);
                t.fragment.local_partition_id = t.fragment.fragment_id;
                t.fragment.operation_kind = "pipeline_activation";
                t.fragment.dependency_fragment_ids.assign(terminals[stage - 1].begin(),
                                                          terminals[stage - 1].end());
                t.scheduling_dependency_fragment_ids.clear();
                auto &op = t.collective_operation.emplace();
                op.collective_id = t.fragment.fragment_id + "::collective";
                op.request_id = t.fragment.request_id;
                op.fragment_id = t.fragment.fragment_id;
                op.model_execution_call_id = call.call_id;
                op.collective_type = "sendrecv";
                op.participants = {
                    (parallel_pd_enabled(p) && call.phase != Runtime::ModelCallPhase::Prefill
                         ? rep.stages[stage - 1].decode_tp_devices
                         : rep.stages[stage - 1].tp_devices)[rank],
                    (parallel_pd_enabled(p) && call.phase != Runtime::ModelCallPhase::Prefill
                         ? rep.stages[stage].decode_tp_devices
                         : rep.stages[stage].tp_devices)[rank]};
                check(op.participants[0] != op.participants[1],
                      "adjacent PP rank must use distinct devices");
                op.message_bytes =
                    exact(static_cast<long double>(rows) * p.hidden_size * p.element_bytes);
                handoffs[stage].push_back(t.fragment.fragment_id);
                result.push_back(std::move(t));
            }
        }
        if (stage > 0 && !v.kv_operation)
            for (auto *deps :
                 {&v.fragment.dependency_fragment_ids, &v.scheduling_dependency_fragment_ids}) {
                bool cross = false;
                deps->erase(std::remove_if(deps->begin(), deps->end(),
                                           [&](const auto &id) {
                                               if (owner_stage.at(id) < stage) {
                                                   cross = true;
                                                   return true;
                                               }
                                               return false;
                                           }),
                            deps->end());
                if (cross)
                    deps->insert(deps->end(), handoffs.at(stage).begin(), handoffs.at(stage).end());
            }
        result.push_back(std::move(v));
    }
    std::map<std::string, std::string> request_owner;
    for (const auto &v : result)
        request_owner.emplace(v.fragment.fragment_id, v.fragment.request_id);
    for (auto &v : result) {
        auto &deps = v.fragment.dependency_fragment_ids;
        deps.erase(std::remove_if(deps.begin(), deps.end(),
                                  [&](const auto &id) {
                                      if (request_owner.at(id) == v.fragment.request_id)
                                          return false;
                                      // Batch-wide readiness is a scheduling gate. Data references
                                      // retain their request identity and cannot borrow another KV
                                      // owner.
                                      v.scheduling_dependency_fragment_ids.push_back(id);
                                      return true;
                                  }),
                   deps.end());
        auto &gates = v.scheduling_dependency_fragment_ids;
        std::sort(gates.begin(), gates.end());
        gates.erase(std::unique(gates.begin(), gates.end()), gates.end());
        v.expected_fragment_count_for_call = result.size();
    }
    const auto combines = std::count_if(input.begin(), input.end(), [](const auto &v) {
        return v.fragment.operation_kind.find("::moe_combine") != std::string::npos;
    });
    const auto bound = parallel_expansion_bound(p, request, call.request_ids.size(),
                                                static_cast<size_t>(combines));
    check(result.size() <= input.size() + bound.added_fragments,
          "parallel expansion exceeded bound");
    return result;
}
} // namespace TileSim::Core
