#include "Core/ExecutionPartitionProgram.h"
#include "Core/TraceResourceEvents.h"
#include "Core/DenseModelExecution.h"
#include <algorithm>
#include <cmath>
#include <stdexcept>
namespace TileSim::Core {
namespace {
void require(bool ok, const char *why) {
    if (!ok)
        throw std::runtime_error(std::string("PARTITION_PROGRAM_INVALID: ") + why);
}
void keys(const JsonObject &o, const std::set<std::string> &expected) {
    require(o.size() == expected.size(), "required fields missing or unknown fields supplied");
    for (const auto &[k, v] : o) {
        (void)v;
        require(expected.count(k), "unknown field");
    }
}
const JsonObject &object(const JsonValue &v) {
    require(v.is_object(), "object required");
    return v.as_object();
}
std::string text(const JsonObject &o, const char *key) {
    const auto &v = o.at(key);
    require(v.is_string() && !v.as_string().empty(), "nonempty string required");
    return v.as_string();
}
uint64_t number(const JsonObject &o, const char *key) {
    const auto &v = o.at(key);
    require(v.is_number() && std::isfinite(v.as_number()) && v.as_number() >= 0 &&
                v.as_number() <= 9007199254740991. && std::floor(v.as_number()) == v.as_number(),
            "exact nonnegative integer required");
    return static_cast<uint64_t>(v.as_number());
}
void checked(const ContractResult &r) {
    if (!r.succeeded())
        throw std::runtime_error(r.errors.front().code + ": " + r.errors.front().message);
}
} // namespace
uint64_t NetworkProxyProgressProfile::advance(const std::string &endpoint, uint64_t ready,
                                              uint64_t service) const {
    const auto found = unavailable.find(endpoint);
    if (found != unavailable.end()) {
        const auto &intervals = found->second;
        auto it = std::upper_bound(intervals.begin(), intervals.end(), ready,
            [](const uint64_t time, const auto &interval) { return time < interval.second; });
        for (; it != intervals.end(); ++it) {
            if (ready < it->first) {
                const auto available = it->first - ready;
                if (service <= available)
                    return ready + service;
                service -= available;
            }
            ready = it->second;
        }
    }
    require(service <= UINT64_MAX - ready, "network proxy service time overflow");
    return ready + service;
}

ExecutionPartitionProgram parse_execution_partition_program(const std::string &json) {
    require(json.size() <= 64ULL * 1024 * 1024, "size budget exceeded");
    const auto root = JsonParser(json).parse();
    const auto &o = object(root);
    std::set<std::string> root_fields{"schema_version", "program_id", "model_id", "model_revision",
                                      "windows"};
    if (o.count("buffers"))
        root_fields.insert("buffers");
    if (o.count("device_compute_lanes"))
        root_fields.insert("device_compute_lanes");
    if (o.count("network_proxy_progress"))
        root_fields.insert("network_proxy_progress");
    keys(o, root_fields);
    require(text(o, "schema_version") == "tilesim.execution_partition_program.v1",
            "schema unsupported");
    ExecutionPartitionProgram p;
    p.program_id = text(o, "program_id");
    p.model_id = text(o, "model_id");
    p.model_revision = text(o, "model_revision");
    if (o.count("network_proxy_progress")) {
        const auto &spec = object(o.at("network_proxy_progress"));
        std::set<std::string> fields{"profile_id", "domain_id", "communicator_id",
                                     "post_service_ps", "completion_service_ps", "channel_credits",
                                     "channels"};
        const auto unavailable = spec.find("unavailable");
        if (unavailable != spec.end())
            fields.insert("unavailable");
        keys(spec, fields);
        auto &proxy = p.network_proxy_progress.emplace();
        proxy.profile_id = text(spec, "profile_id");
        proxy.domain_id = text(spec, "domain_id");
        proxy.communicator_id = text(spec, "communicator_id");
        proxy.post_service_ps = number(spec, "post_service_ps");
        proxy.completion_service_ps = number(spec, "completion_service_ps");
        proxy.channel_credits = number(spec, "channel_credits");
        require(proxy.channel_credits > 0 && proxy.channel_credits <= 4096,
                "network proxy channel credits outside supported range");
        const auto &channels = object(spec.at("channels"));
        for (const auto &[partition, value] : channels) {
            (void)value;
            proxy.channels.emplace(partition, number(channels, partition.c_str()));
        }
        if (unavailable != spec.end()) {
            for (const auto &[endpoint, value] : object(unavailable->second)) {
                require(value.is_array(), "network proxy availability requires interval array");
                auto &intervals = proxy.unavailable[endpoint];
                for (const auto &entry : value.as_array()) {
                    const auto &range = object(entry);
                    keys(range, {"begin_ps", "end_ps"});
                    const auto begin = number(range, "begin_ps"), end = number(range, "end_ps");
                    require(begin < end && (intervals.empty() || intervals.back().second <= begin),
                            "network proxy intervals overlap or have invalid order");
                    intervals.emplace_back(begin, end);
                }
            }
        }
    }
    if (o.count("device_compute_lanes")) {
        const auto &lanes = object(o.at("device_compute_lanes"));
        for (const auto &[placement, value] : lanes) {
            (void)value;
            const auto count = number(lanes, placement.c_str());
            require(!placement.empty() && count >= 1 && count <= 4096,
                    "device compute lanes require a placement and 1 to 4096 lanes");
            p.device_compute_lanes.emplace(placement, static_cast<uint32_t>(count));
        }
    }
    if (o.count("buffers")) {
        const auto &buffers = object(o.at("buffers"));
        require(buffers.size() <= 4096, "buffer pool budget exceeded");
        for (const auto &[id, value] : buffers) {
            require(!id.empty(), "buffer pool identity required");
            const auto &b = object(value);
            keys(b, {"placement", "capacity_bytes"});
            PartitionBufferPool pool{text(b, "placement"), number(b, "capacity_bytes")};
            require(pool.capacity_bytes > 0, "positive buffer capacity required");
            p.buffers.emplace(id, std::move(pool));
        }
    }
    const auto &windows = o.at("windows");
    require(windows.is_array() && !windows.as_array().empty() &&
                windows.as_array().size() <= 100000,
            "bounded windows required");
    long double budget = 100;
    for (const auto &v : windows.as_array()) {
        const auto &w = object(v);
        std::set<std::string> window_fields{"request_id", "phase",     "token_begin",
                                            "token_end",  "partition", "resources"};
        if (w.count("buffer_edges"))
            window_fields.insert("buffer_edges");
        keys(w, window_fields);
        const auto id = text(w, "request_id"), phase = text(w, "phase");
        require(phase == "prefill" || phase == "decode", "phase unsupported");
        const auto begin = number(w, "token_begin"), end = number(w, "token_end");
        require(begin < end && end <= 2097152, "token window invalid");
        PartitionWindow entry;
        entry.partition = parse_execution_partition_object(object(w.at("partition")));
        Runtime::ModelExecutionCall call;
        call.call_id = "validate";
        call.request_ids = {id};
        call.token_begin[id] = begin;
        call.token_end[id] = end;
        call.phase =
            phase == "prefill" ? Runtime::ModelCallPhase::Prefill : Runtime::ModelCallPhase::Decode;
        const auto built = Execution::ExecutionFragmentBuilder().build(call, entry.partition);
        checked(built.result);
        const auto &resources = object(w.at("resources"));
        require(resources.size() == entry.partition.slices.size(),
                "one resource per slice required");
        std::vector<std::pair<uint64_t, uint64_t>> ranges;
        budget += 20;
        for (const auto &f : built.fragments) {
            const auto found = resources.find(f.local_partition_id);
            require(found != resources.end(), "missing slice resource");
            const auto &r = object(found->second);
            PartitionResourceSpec spec;
            auto &d = spec.descriptor;
            const auto kind = text(r, "kind");
            if (kind == "device") {
                std::set<std::string> fields = {"kind", "placement", "stream", "flops",
                                                "memory_bytes"};
                if (r.count("kernel"))
                    fields.insert("kernel");
                keys(r, fields);
                spec.placement = text(r, "placement");
                d.device_stream_id = text(r, "stream");
                d.device_flop_count = static_cast<double>(number(r, "flops"));
                d.device_memory_bytes = number(r, "memory_bytes");
                d.device_shape = f.tensor_extent;
                if (r.count("kernel")) {
                    const auto &k = object(r.at("kernel"));
                    auto &task = spec.kernel.emplace();
                    task.kernel_family = text(k, "family");
                    std::set<std::string> fields = {"family", "key", "size", "scalar_flops"};
                    if (task.kernel_family == "matmul") {
                        fields.insert({"m", "n", "k", "batch"});
                        task.matrix_m = number(k, "m");
                        task.matrix_n = number(k, "n");
                        task.matrix_k = number(k, "k");
                        task.matrix_batch_count = number(k, "batch");
                        require(task.matrix_m && task.matrix_n && task.matrix_k &&
                                    task.matrix_batch_count,
                                "matmul dimensions must be positive");
                    } else if (task.kernel_family == "attention_prefill" ||
                               task.kernel_family == "attention_decode") {
                        fields.insert("blocks");
                        task.attention_blocks = number(k, "blocks");
                        require(task.attention_blocks > 0, "attention blocks must be positive");
                    } else
                        require(task.kernel_family == "elementwise", "unsupported kernel family");
                    keys(k, fields);
                    task.kernel_key = text(k, "key");
                    task.kernel_size = number(k, "size");
                    task.scalar_flops = static_cast<double>(number(k, "scalar_flops"));
                    require(task.kernel_size > 0 && task.scalar_flops <= d.device_flop_count,
                            "invalid kernel size or scalar demand");
                }
                require(f.completion_condition == "device_task_completed" ||
                            f.completion_condition == "all_resources_completed",
                        "device completion condition mismatch");
            } else {
                require(kind == "allreduce" || kind == "reducescatter" ||
                            kind == "allgather" || kind == "alltoall" || kind == "sendrecv",
                        "resource kind unsupported");
                keys(r, {"kind", "participants", "bytes", "chunk_bytes"});
                const auto &members = r.at("participants");
                require(members.is_array() && members.as_array().size() >= 2 &&
                            members.as_array().size() <= 64,
                        "participants invalid");
                std::set<std::string> seen;
                for (const auto &m : members.as_array()) {
                    require(m.is_string() && !m.as_string().empty() &&
                                seen.insert(m.as_string()).second,
                            "participant invalid or duplicate");
                    d.participants.push_back(m.as_string());
                }
                d.parallel_kind = ParallelResourceKind::TensorParallel;
                if (kind == "sendrecv")
                    d.parallel_kind = ParallelResourceKind::PipelineParallel;
                else if (kind == "alltoall")
                    d.parallel_kind = ParallelResourceKind::ExpertParallel;
                else if (kind == "allgather")
                    d.tensor_collective = ExecutionResourceDescriptor::TensorCollective::AllGather;
                else if (kind == "reducescatter")
                    d.tensor_collective = ExecutionResourceDescriptor::TensorCollective::ReduceScatter;
                d.communication_bytes = number(r, "bytes");
                d.communication_chunk_bytes = number(r, "chunk_bytes");
                require(f.completion_condition == "collective_completed" ||
                            f.completion_condition == "all_resources_completed",
                        "communication completion condition mismatch");
                const long double chunks =
                    d.communication_chunk_bytes
                        ? 1 + (d.communication_bytes
                                   ? (d.communication_bytes - 1) / d.communication_chunk_bytes
                                   : 0)
                        : 1;
                budget += 8.L * d.participants.size() * d.participants.size() * chunks;
            }
            checked(ExecutionResourceIntentBuilder().build(f, d).result);
            entry.resources.emplace(f.local_partition_id, std::move(spec));
            ranges.emplace_back(f.data_begin_token, f.data_end_token);
            budget += p.buffers.empty() ? 4 : 6;
            require(budget <= 10000000, "DES event budget exceeded");
        }
        if (w.count("buffer_edges")) {
            const auto &evidence = entry.partition.evidence;
            const auto declared = [&](const std::string &field) {
                return std::find(evidence.observed_fields.begin(), evidence.observed_fields.end(),
                                 field) != evidence.observed_fields.end() ||
                       std::find(evidence.inferred_fields.begin(), evidence.inferred_fields.end(),
                                 field) != evidence.inferred_fields.end();
            };
            require(declared("buffers") && declared("buffer_edges"),
                    "buffer capacity and lifetime provenance required");
            const auto &edges = w.at("buffer_edges");
            require(edges.is_array() && edges.as_array().size() <= 100000,
                    "bounded buffer edges required");
            std::map<std::string, const Execution::ExecutionFragment *> fragments;
            for (const auto &f : built.fragments)
                fragments.emplace(f.local_partition_id, &f);
            std::set<std::pair<std::string, std::string>> unique;
            for (const auto &value : edges.as_array()) {
                const auto &edge = object(value);
                keys(edge, {"producer", "consumers", "pool", "bytes"});
                const auto producer = text(edge, "producer"), pool = text(edge, "pool");
                require(fragments.count(producer) && p.buffers.count(pool),
                        "unknown buffer producer or pool");
                require(unique.emplace(producer, pool).second, "duplicate producer pool");
                Execution::FragmentBufferOutput output;
                output.pool_id = pool;
                output.bytes = number(edge, "bytes");
                require(output.bytes && output.bytes <= p.buffers.at(pool).capacity_bytes,
                        "buffer output exceeds capacity");
                const auto local = [&](const std::string &id) {
                    const auto &spec = entry.resources.at(id);
                    const auto &placement = p.buffers.at(pool).placement;
                    return spec.placement == placement ||
                           std::find(spec.descriptor.participants.begin(),
                                     spec.descriptor.participants.end(),
                                     placement) != spec.descriptor.participants.end();
                };
                require(local(producer), "buffer producer placement mismatch");
                const auto &consumers = edge.at("consumers");
                require(consumers.is_array() && !consumers.as_array().empty() &&
                            consumers.as_array().size() <= built.fragments.size(),
                        "bounded nonempty consumers required");
                std::set<std::string> seen;
                for (const auto &consumer : consumers.as_array()) {
                    require(consumer.is_string(), "consumer identity required");
                    const auto &id = consumer.as_string();
                    require(fragments.count(id) && id != producer && seen.insert(id).second,
                            "invalid consumer");
                    const auto &deps = fragments.at(id)->dependency_fragment_ids;
                    require(std::find(deps.begin(), deps.end(),
                                      fragments.at(producer)->fragment_id) != deps.end(),
                            "buffer consumer must depend directly on producer");
                    require(local(id), "buffer consumer placement mismatch");
                    output.consumer_fragment_ids.push_back(id);
                }
                entry.buffer_outputs[producer].push_back(std::move(output));
            }
        }
        // Gaps in a request window must not silently count as executed model work.
        std::sort(ranges.begin(), ranges.end());
        uint64_t covered = begin;
        for (const auto &[a, b] : ranges) {
            require(a <= covered, "token coverage gap");
            covered = std::max(covered, b);
        }
        require(covered == end, "incomplete token coverage");
        require(
            p.windows
                .emplace(PartitionWindowKey{id, phase == "prefill", begin, end}, std::move(entry))
                .second,
            "duplicate window");
    }
    p.event_budget = static_cast<uint64_t>(budget);
    return p;
}
void validate_partition_program(const ExecutionPartitionProgram &program,
                                const S1RuntimeTrace &trace, const Fabric::TopologySpec &topology) {
    const auto &p = trace.dense_execution;
    require(program.model_id == p.model_id && program.model_revision == p.model_revision,
            "model identity mismatch");
    require(!p.moe_des.enabled && !p.attention_des.enabled && !p.gemm_des.enabled &&
                p.pd_prefill_device.empty() && (!trace.policy.prefill_decode_separation || p.parallel_plan.enabled()) &&
                trace.runtime_interruptions.empty(),
            "generated detailed execution, MoE, PD and interruption combinations unsupported");
    std::map<std::string, const S1RuntimeRequest *> requests;
    for (const auto &r : trace.requests) {
        require((!r.prefix_reuse_tokens || p.parallel_plan.enabled()) && !r.automatic_prefix_cache,
                "imported windows require explicit prefix facts");
        requests.emplace(r.request_id, &r);
    }
    std::set<std::string> devices;
    for (const auto &d : topology.devices)
        devices.insert(d.device_id);
    for (const auto &[placement, lanes] : program.device_compute_lanes) {
        (void)lanes;
        require(devices.count(placement), "device compute lane placement outside topology");
    }
    if (program.network_proxy_progress) {
        const auto &proxy = *program.network_proxy_progress;
        const auto domain = std::find_if(topology.domains.begin(), topology.domains.end(),
            [&](const auto &item) { return item.domain_id == proxy.domain_id; });
        require(domain != topology.domains.end() && domain->domain_type == Fabric::FabricDomainKind::ScaleOut &&
                    domain->module_binding == "flow_scale_out_des",
                "network proxy progress requires a scale-out Flow DES domain");
        for (const auto &[endpoint, intervals] : proxy.unavailable) {
            (void)intervals;
            require(devices.count(endpoint), "network proxy endpoint outside topology");
        }
        require(!proxy.channels.empty(), "network proxy progress requires declared channels");
    }
    std::map<std::string, long double> scratch;
    for (const auto &[id, pool] : program.buffers) {
        (void)id;
        require(devices.count(pool.placement), "buffer placement outside topology");
        scratch[pool.placement] += pool.capacity_bytes;
    }
    for (const auto &r : trace.requests) {
        if (p.parallel_plan.enabled()) continue; // Stage placement is checked by the parallel host.
        const long double h = p.hidden_size,
                          k = static_cast<long double>(p.kv_heads) *
                              (static_cast<long double>(p.attention_head_dimension())),
                          f = p.intermediate_size;
        require(!r.participants.empty(), "request participants required");
        const long double weights =
            ((2 * h * p.attention_heads * p.attention_head_dimension() + 2 * h * k + 3 * h * f) * p.layers + 2 * h * p.vocab_size) *
            p.element_bytes / r.participants.size();
        for (const auto &id : r.participants)
            require(weights + p.kv_capacity_bytes_per_rank + scratch[id] <=
                        placement_memory_bytes(p, id),
                    "weights, KV and buffers exceed device memory");
    }
    for (const auto &[key, w] : program.windows) {
        const auto &[id, prefill, begin, end] = key;
        const auto it = requests.find(id);
        require(it != requests.end(), "unknown request");
        const auto &r = *it->second;
        require(prefill ? end <= r.prompt_tokens : (begin >= 1 && end <= r.decode_tokens),
                "window outside request");
        const auto valid_device = [&](const std::string &id) {
            return devices.count(id) && std::find(r.participants.begin(), r.participants.end(),
                                                  id) != r.participants.end();
        };
        if(p.parallel_plan.enabled()&&p.parallel_plan.replicas.front().stages.size()>1) {
            for(const auto& slice:w.partition.slices)
                require(slice.operation_kind.find("layer_")!=std::string::npos || slice.operation_kind.find("final_norm")!=std::string::npos || slice.operation_kind.find("sampling")!=std::string::npos,
                        "parallel imported partition requires explicit layer ownership");
        }
        for (const auto &[name, spec] : w.resources) {
            (void)name;
            if (!spec.placement.empty()) {
                require(valid_device(spec.placement), "placement outside request topology");
                const auto placement = p.device_placements.find(spec.placement);
                const auto &efficiency = placement == p.device_placements.end()
                                             ? p.kernel_efficiency
                                             : placement->second.kernel_efficiency;
                require(!efficiency.enabled || spec.kernel.has_value(),
                        "kernel efficiency requires explicit kernel descriptors for every device "
                        "slice");
            }
            for (const auto &id : spec.descriptor.participants)
                require(valid_device(id), "communication participant outside request topology");
        }
    }
}
std::vector<FragmentResourceIntent> build_partition_execution(
    const ExecutionPartitionProgram &program, const Runtime::ModelExecutionCall &call,
    std::vector<FragmentResourceIntent> stages, std::set<PartitionWindowKey> &consumed,
    const TraceNetworkEvents *trace_network) {
    require(!call.recompute && call.moe_routing_mode == Runtime::MoeRoutingMode::NotApplicable,
            "call semantics unsupported");
    // Physical cache dependencies stay request-local. The host orders cache
    // reservations, while imported work waits only for its own request's pages.
    std::map<std::string, std::string> cache_tails;
    for (const auto &s : stages)
        cache_tails[s.fragment.request_id] = s.fragment.fragment_id;
    for (const auto &id : call.request_ids) {
        const PartitionWindowKey key{id, call.phase == Runtime::ModelCallPhase::Prefill,
                                     call.token_begin.at(id), call.token_end.at(id)};
        const auto it = program.windows.find(key);
        require(it != program.windows.end(), "no partition matches actual runtime call window");
        require(consumed.insert(key).second, "window executed more than once");
        auto member = call;
        member.request_ids = {id};
        const auto built =
            Execution::ExecutionFragmentBuilder().build(member, it->second.partition);
        checked(built.result);
        const auto cache_tail = cache_tails[id];
        std::map<std::string, std::string> fragment_ids;
        for (const auto &f : built.fragments)
            fragment_ids.emplace(f.local_partition_id, f.fragment_id);
        for (auto f : built.fragments) {
            if (f.dependency_fragment_ids.empty() && !cache_tail.empty())
                f.dependency_fragment_ids.push_back(cache_tail);
            const auto &spec = it->second.resources.at(f.local_partition_id);
            auto descriptor = spec.descriptor;
            if (trace_network && !descriptor.participants.empty()) {
                const auto found = trace_network->demands.find(TraceFlowKey{key, f.local_partition_id});
                require(found != trace_network->demands.end(),
                        "network flow missing for communication fragment");
                descriptor.communication_bytes = found->second.bytes;
                descriptor.communication_chunk_bytes = found->second.chunk_bytes;
            }
            auto result = ExecutionResourceIntentBuilder().build(f, descriptor);
            checked(result.result);
            if (result.intent.device_task) {
                auto &task = *result.intent.device_task;
                task.placement_id = spec.placement;
                if (spec.kernel) {
                    task.kernel_family = spec.kernel->kernel_family;
                    task.kernel_key = spec.kernel->kernel_key;
                    task.kernel_size = spec.kernel->kernel_size;
                    task.scalar_flops = spec.kernel->scalar_flops;
                    task.matrix_m = spec.kernel->matrix_m;
                    task.matrix_n = spec.kernel->matrix_n;
                    task.matrix_k = spec.kernel->matrix_k;
                    task.matrix_batch_count = spec.kernel->matrix_batch_count;
                    task.attention_blocks = spec.kernel->attention_blocks;
                }
            }
            const auto outputs = it->second.buffer_outputs.find(f.local_partition_id);
            if (outputs != it->second.buffer_outputs.end()) {
                result.intent.buffer_outputs = outputs->second;
                for (auto &output : result.intent.buffer_outputs)
                    for (auto &consumer : output.consumer_fragment_ids)
                        consumer = fragment_ids.at(consumer);
            }
            stages.push_back(std::move(result.intent));
        }
    }
    for (auto &s : stages)
        s.expected_fragment_count_for_call = stages.size();
    return stages;
}
} // namespace TileSim::Core
