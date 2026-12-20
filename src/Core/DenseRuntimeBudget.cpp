#include "DenseRuntimePlan.h"
#include "Core/AttentionWindow.h"
#include "Core/DenseModelExecution.h"
#include "Core/RuntimeBatchLowering.h"
#include "Core/TileLangModelExecution.h"
#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>

#include "S6_Fabric/FlowDesFabricModule.h"
#include "S6_Fabric/SueFabricModule.h"
#include "S6_Fabric/NativeOnlineFabricModule.h"
#include "S6_Fabric/SueSystemCFabricModule.h"

namespace TileSim::Core::DenseRuntime {

// Budget reachability and demand execution must choose the same domain.
const Fabric::DomainSpec *Plan::select_network_domain(const std::string &source,
                                                       const std::string &destination) const {
    const auto group = [&](const std::string& id) {
        const auto d=std::find_if(input.topology.devices.begin(),input.topology.devices.end(),
            [&](const auto& x){return x.device_id==id;});
        return d==input.topology.devices.end()?std::string{}:d->group_id;
    };
    const auto source_group=group(source);
    const auto preferred=!source_group.empty()&&source_group==group(destination)
        ?Fabric::FabricDomainKind::ScaleUp:Fabric::FabricDomainKind::ScaleOut;
    const Fabric::DomainSpec* chosen=nullptr;
    for(const auto& domain:input.topology.domains) {
        const auto has=[&](const std::string& id){return std::find(domain.member_devices.begin(),domain.member_devices.end(),id)!=domain.member_devices.end();};
        if(!has(source)||!has(destination))continue;
        if(!chosen || ((domain.domain_type==preferred)!=(chosen->domain_type==preferred)
                ?domain.domain_type==preferred:domain.domain_id<chosen->domain_id))chosen=&domain;
    }
    return chosen;
}

void Plan::prepare_budget(const S7HostRequest &request) {
    // Online shared calls are only known after scheduling. A per-member bound can
    // exceed the ceiling even though fewer events will actually be committed.
    const bool shared_online_budget = !partial_boundary && !joint_checkpoint && !partition_program &&
        !device_commands && (!host_work || online_return) && !trace.runtime_replay.enabled() &&
        !trace.policy.prefill_decode_separation && (incremental || trace.policy.pressure_policy == "disabled") &&
        trace.runtime_interruptions.empty() && trace.requests.size() > 1 &&
        trace.policy.max_batch_size > 1 && trace.policy.max_active_requests > 1;
    event_budget = 0;
    estimate_exceeded = false;
    try {
        event_budget = partition_program ? partition_program->event_budget : dense_execution_event_budget(trace);
    } catch (const DenseEventEstimateExceeded &) {
        if (!shared_online_budget) throw;
        estimate_exceeded = true;
        event_budget = kDenseExecutionEventLimit;
    }
    if (device_commands) {
        uint64_t max_expansion = 1;
        for (const auto &[_, rule] : device_commands->rules)
            max_expansion = std::max(max_expansion, rule.kernel_commands + rule.setup_bytes.size());
        if (event_budget > 10000000 / max_expansion)
            throw std::runtime_error("DEVICE_COMMAND_PROGRAM_EVENT_BUDGET");
        event_budget *= max_expansion;
    }
    // Each call can emit one event for its modeled host return service.
    if (host_work) {
        if (trace.runtime_replay.calls.size() > 10000000 - event_budget)
            throw std::runtime_error("LOGICAL_HOST_WORK_EVENT_BUDGET");
        event_budget += trace.runtime_replay.calls.size();
    }
    // Explicit asynchronous Fabric adds service/intervention events beyond stage expansion.
    // Keep a declared hard ceiling; never disable the global budget for detailed mode.
    for (const auto &binding : input.topology.module_bindings) {
        const auto mode = binding.override_params.find("service_mode");
        const auto dynamic = binding.override_params.find("dynamic_mode");
        const bool online_sue = binding.module_name == "sue_scale_up_des" && dynamic != binding.override_params.end() && dynamic->second == "online_step_v1";
        if (!online_sue && (mode == binding.override_params.end() || mode->second == "legacy_reserved")) continue;
        const auto limit = binding.override_params.find("service_event_budget");
        const auto text = limit == binding.override_params.end() ? std::string(online_sue ? "200000" : "10000") : limit->second;
        if (text.empty() || text.find_first_not_of("0123456789") != std::string::npos)
            throw std::runtime_error("DENSE_FABRIC_SERVICE_BUDGET_INVALID");
        const auto value = std::stoull(text);
        if (!value || value > 1000000 || event_budget > 10000000 - value)
            throw std::runtime_error("DENSE_FABRIC_SERVICE_BUDGET_EXCEEDED");
        event_budget += value;
    }
    if (trace_network) {
        // The parsed budget already includes the partition fallback demands.
        // Replace their cost with the selected Trace demands before bounding DES.
        long double selected_budget = event_budget;
        for (const auto &[key, demand] : trace_network->demands) {
            const auto &fallback = partition_program->windows.at(key.first)
                                       .resources.at(key.second).descriptor;
            const auto chunks = [](uint64_t bytes, uint64_t chunk_bytes) -> uint64_t {
                return chunk_bytes ? 1 + (bytes ? (bytes - 1) / chunk_bytes : 0) : 1;
            };
            const long double multiplier = 8.L * fallback.participants.size() *
                                           fallback.participants.size();
            selected_budget += multiplier *
                               (static_cast<long double>(chunks(demand.bytes, demand.chunk_bytes)) -
                                static_cast<long double>(chunks(fallback.communication_bytes,
                                                                 fallback.communication_chunk_bytes)));
        }
        if (selected_budget < 1.L || selected_budget > 10000000.L)
            throw std::runtime_error("TRACE_NETWORK_EVENT_BUDGET_EXCEEDED");
        event_budget = static_cast<uint64_t>(selected_budget);
    }
    uint64_t imported_parallel_transfers = 0;
    if (partition_program && p.parallel_plan.enabled()) {
        // Every imported request window may grow each stage/rank pool and add
        // pipeline/MoE replication transfers. Batched windows overbound shared calls.
        long double expanded_budget = event_budget;
        const uint64_t fragment_events = partition_program->buffers.empty() ? 4 : 6;
        for (const auto &[key, window] : partition_program->windows) {
            const auto &source = sources.at(std::get<0>(key));
            const auto combines = std::count_if(window.partition.slices.begin(),
                window.partition.slices.end(), [](const auto &slice) {
                    return slice.operation_kind.find("::moe_combine") != std::string::npos;
                });
            const auto bound = parallel_expansion_bound(p, source, 1, static_cast<size_t>(combines));
            // Same per-fragment and two-participant collective bound as the parser.
            expanded_budget += static_cast<long double>(bound.added_fragments) * fragment_events +
                               static_cast<long double>(bound.transfer_fragments) * 32.L;
            if (expanded_budget > 10000000.L ||
                imported_parallel_transfers > 10000000ULL - bound.transfer_fragments)
                throw std::runtime_error("DENSE_EVENT_BUDGET_EXCEEDED: imported parallel expansion");
            imported_parallel_transfers += bound.transfer_fragments;
        }
        event_budget = static_cast<uint64_t>(expanded_budget);
    }
    std::set<std::string> network_endpoints(participants.begin(),participants.end());
    if (failover) network_endpoints.insert(failover->standby_device);
    for(const auto& item:sources)network_endpoints.insert(item.second.participants.begin(),item.second.participants.end());
    if(pd && !parallel_pd){network_endpoints.insert(p.pd_prefill_device);network_endpoints.insert(p.pd_decode_device);}
    if(swap_pressure)network_endpoints.insert(trace.policy.swap_endpoint);
    network_endpoints.insert(p.moe_des.expert_devices.begin(),p.moe_des.expert_devices.end());
    for(const auto& group:p.moe_des.expert_tp_groups)network_endpoints.insert(group.begin(),group.end());
    if(partition_program)for(const auto& window:partition_program->windows)for(const auto& resource:window.second.resources)
        network_endpoints.insert(resource.second.descriptor.participants.begin(),resource.second.descriptor.participants.end());
    if (p.parallel_plan.enabled()) for(const auto& replica:p.parallel_plan.replicas)
        for(const auto& stage:replica.stages) {
            network_endpoints.insert(stage.tp_devices.begin(),stage.tp_devices.end());
            network_endpoints.insert(stage.decode_tp_devices.begin(),stage.decode_tp_devices.end());
            for(const auto& group:stage.expert_tp_groups)network_endpoints.insert(group.begin(),group.end());
        }
    std::set<std::string> reachable_network_domains;
    for(const auto& source:network_endpoints)for(const auto& destination:network_endpoints)if(source!=destination)
        if(const auto* domain=select_network_domain(source,destination))reachable_network_domains.insert(domain->domain_id);
    Fabric::register_builtin_fabric_modules();
    // Callback budgets must match the consumer's accepted dynamic-wait contract.
    // Flow DES permits two wait intervals per hop (including one retry). Other
    // backends default to 64 disjoint intervals per transfer, or declare a
    // bounded limit in the binding. Check that same limit before committing
    // callbacks; timing and the backend's path remain untouched.
    needs_native_history = false;
    size_t max_flow_des_hops = 0;
    uint64_t max_pressure_intervals = 0;
    for (const auto &domain : input.topology.domains) {
        if (!reachable_network_domains.count(domain.domain_id)) continue;
        auto backend = Fabric::FabricRegistry::instance().has_factory(domain.module_binding)
                           ? Fabric::FabricRegistry::instance().create(domain.module_binding)
                           : nullptr;
        if (!backend || (backend->fidelity_level() != Fabric::FidelityLevel::DES &&
             !(backend->fidelity_level() == Fabric::FidelityLevel::Cycle && backend->async_enabled())) ||
            domain.member_devices.size() < 2)
            continue;
        const uint64_t hops = domain.member_devices.size() - 1;
        max_flow_des_hops = std::max(max_flow_des_hops, domain.member_devices.size() - 1);
        if (hops > std::numeric_limits<uint64_t>::max() / 2)
            throw std::runtime_error("DENSE_PRESSURE_EVENT_BUDGET_OVERFLOW");
        needs_native_history |= dynamic_cast<Fabric::SueFabricModule *>(backend.get()) != nullptr;
        const bool flow_backend = dynamic_cast<Fabric::FlowDesFabricModule *>(backend.get()) != nullptr;
        uint64_t limit = flow_backend ? hops * 2 : 64;
        const auto binding = std::find_if(input.topology.module_bindings.begin(),
                                         input.topology.module_bindings.end(),
            [&](const auto &entry) { return entry.module_name == domain.module_binding; });
        if (binding != input.topology.module_bindings.end()) {
            const auto declared = binding->override_params.find("max_pressure_intervals_per_transfer");
            if (declared != binding->override_params.end()) {
                const auto &value = declared->second;
                if (value.empty() || value.size() > 4 ||
                    !std::all_of(value.begin(), value.end(), [](unsigned char c) {
                        return c >= '0' && c <= '9';
                    }))
                    throw std::runtime_error("DENSE_PRESSURE_INTERVAL_LIMIT_INVALID");
                limit = std::stoull(value);
                if (limit == 0 || limit > 4096)
                    throw std::runtime_error("DENSE_PRESSURE_INTERVAL_LIMIT_INVALID");
            }
        }
        pressure_interval_limits.emplace(domain.domain_id, limit);
        max_pressure_intervals = std::max(max_pressure_intervals, limit);
    }
    uint64_t flow_des_transfer_bound = imported_parallel_transfers;
    if (max_flow_des_hops != 0) {
        if (partition_program) {
            for (const auto &[window, entry] : partition_program->windows) {
                (void)window;
                for (const auto &[resource, spec] : entry.resources) {
                    (void)resource;
                    if (!spec.descriptor.participants.empty()) {
                        const uint64_t participants = spec.descriptor.participants.size();
                        uint64_t selected_bytes = spec.descriptor.communication_bytes;
                        uint64_t selected_chunk_bytes = spec.descriptor.communication_chunk_bytes;
                        if (trace_network) {
                            const auto selected = trace_network->demands.find({window, resource});
                            if (selected != trace_network->demands.end()) {
                                selected_bytes = selected->second.bytes;
                                selected_chunk_bytes = selected->second.chunk_bytes;
                            }
                        }
                        const uint64_t chunks = selected_chunk_bytes
                            ? 1 + (selected_bytes ? (selected_bytes - 1) / selected_chunk_bytes : 0)
                            : 1;
                        uint64_t steps_per_chunk = 0;
                        switch (spec.descriptor.parallel_kind) {
                        case ParallelResourceKind::PipelineParallel:
                            steps_per_chunk = 1;
                            break;
                        case ParallelResourceKind::TensorParallel:
                        case ParallelResourceKind::ExpertParallel:
                        case ParallelResourceKind::MoeExpert:
                            if (participants > 1 &&
                                participants - 1 >
                                    std::numeric_limits<uint64_t>::max() / (2ULL * participants))
                                throw std::runtime_error("DENSE_PRESSURE_EVENT_BUDGET_OVERFLOW");
                            steps_per_chunk = 2 * participants * (participants - 1);
                            break;
                        case ParallelResourceKind::Local:
                            break;
                        }
                        if (steps_per_chunk > std::numeric_limits<uint64_t>::max() / chunks)
                            throw std::runtime_error("DENSE_PRESSURE_EVENT_BUDGET_OVERFLOW");
                        const uint64_t transfer_steps = steps_per_chunk * chunks;
                        if (flow_des_transfer_bound >
                            std::numeric_limits<uint64_t>::max() - transfer_steps)
                            throw std::runtime_error("DENSE_PRESSURE_EVENT_BUDGET_OVERFLOW");
                        flow_des_transfer_bound += transfer_steps;
                    }
                }
            }
        } else {
            uint64_t model_calls = 0;
            const auto add_model_calls = [&](const uint64_t count) {
                if (model_calls > std::numeric_limits<uint64_t>::max() - count)
                    throw std::runtime_error("DENSE_PRESSURE_EVENT_BUDGET_OVERFLOW");
                model_calls += count;
            };
            if (trace.runtime_replay.enabled()) {
                add_model_calls(trace.runtime_replay.calls.size());
            } else {
                for (const auto &[request_id, source] : sources) {
                    (void)request_id;
                    const auto prefill_calls =
                        trace.policy.chunked_prefill_tokens
                            ? (source.prompt_tokens + trace.policy.chunked_prefill_tokens - 1) /
                                  trace.policy.chunked_prefill_tokens
                            : 1;
                    add_model_calls(prefill_calls);
                    add_model_calls(source.decode_tokens - 1);
                }
            }
            for (const auto &interruption : trace.runtime_interruptions) {
                add_model_calls(interruption.cache_policy == "recompute");
            }
            if (trace.policy.pressure_policy == "tilesim.priority_recompute.v1")
                for (const auto &[request_id, source] : sources) {
                    (void)request_id;
                    add_model_calls(source.decode_tokens);
                }
            uint64_t max_rows = 0;
            for (const auto &[request_id, source] : sources) {
                (void)request_id;
                if (source.prompt_tokens >
                    std::numeric_limits<uint64_t>::max() - (source.decode_tokens - 1))
                    throw std::runtime_error("DENSE_PRESSURE_EVENT_BUDGET_OVERFLOW");
                const auto context_rows = source.prompt_tokens + source.decode_tokens - 1;
                if (max_rows > std::numeric_limits<uint64_t>::max() - context_rows)
                    throw std::runtime_error("DENSE_PRESSURE_EVENT_BUDGET_OVERFLOW");
                max_rows += context_rows;
            }
            uint64_t demand_steps_per_call = 0;
            if (tp > 1) {
                if (tp - 1 > std::numeric_limits<uint64_t>::max() / tp)
                    throw std::runtime_error("DENSE_PRESSURE_EVENT_BUDGET_OVERFLOW");
                const uint64_t network = tp * (tp - 1);
                if (network > std::numeric_limits<uint64_t>::max() / 2ULL)
                    throw std::runtime_error("DENSE_PRESSURE_EVENT_BUDGET_OVERFLOW");
                const uint64_t demand_steps_per_collective = 2ULL * network;
                uint64_t collectives_per_call = 2 * p.layers + 2;
                if (p.gemm_des.enabled) {
                    const auto selected = [&](const std::string &selector) {
                        return p.gemm_des.operation_selectors.empty() ||
                               std::find(p.gemm_des.operation_selectors.begin(),
                                         p.gemm_des.operation_selectors.end(),
                                         selector) != p.gemm_des.operation_selectors.end();
                    };
                    const auto pieces = [&](uint64_t columns) {
                        const uint64_t row_tiles = max_rows / p.gemm_des.tile_rows +
                                                   (max_rows % p.gemm_des.tile_rows != 0);
                        const uint64_t column_tiles = columns / p.gemm_des.tile_columns +
                                                      (columns % p.gemm_des.tile_columns != 0);
                        if (row_tiles &&
                            column_tiles > std::numeric_limits<uint64_t>::max() / row_tiles)
                            throw std::runtime_error("DENSE_PRESSURE_EVENT_BUDGET_OVERFLOW");
                        return row_tiles * column_tiles;
                    };
                    uint64_t extra = 0;
                    const auto add_collective_bound = [&](const uint64_t pieces_per_layer) {
                        if (p.layers > std::numeric_limits<uint64_t>::max() / pieces_per_layer)
                            throw std::runtime_error("DENSE_PRESSURE_EVENT_BUDGET_OVERFLOW");
                        const auto added = p.layers * pieces_per_layer;
                        if (extra > std::numeric_limits<uint64_t>::max() - added)
                            throw std::runtime_error("DENSE_PRESSURE_EVENT_BUDGET_OVERFLOW");
                        extra += added;
                    };
                    if (selected("prefill/attention_output") || selected("decode/attention_output"))
                        add_collective_bound(pieces(p.hidden_size));
                    if (selected("prefill/activation_down") || selected("decode/activation_down"))
                        add_collective_bound(pieces(p.hidden_size));
                    if (extra > std::numeric_limits<uint64_t>::max() - collectives_per_call)
                        throw std::runtime_error("DENSE_PRESSURE_EVENT_BUDGET_OVERFLOW");
                    collectives_per_call += extra;
                }
                // Every progressive output region emits its own collective and callbacks.
                for(const auto &selection:p.tilelang_kernels) {
                    if(selection.output_policy!="tile_ready_allreduce")continue;
                    const auto repeats=selection.instances.empty()?p.layers:selection.instances.size();
                    const auto pieces=tilelang_output_slice_count(selection);
                    if(pieces && repeats>(10000000-collectives_per_call)/pieces)
                        throw std::runtime_error("DENSE_PRESSURE_EVENT_BUDGET_OVERFLOW");
                    collectives_per_call+=repeats*pieces;
                }
                if (demand_steps_per_collective &&
                    collectives_per_call >
                        std::numeric_limits<uint64_t>::max() / demand_steps_per_collective)
                    throw std::runtime_error("DENSE_PRESSURE_EVENT_BUDGET_OVERFLOW");
                demand_steps_per_call = collectives_per_call * demand_steps_per_collective;
            }
            // Local fused stages emit no expert dispatch/return or TP flows.
            // Keep every other source of network feedback in the bound, and
            // retain the conservative estimate for non-local/invalid inputs.
            const bool local_fused_moe = p.moe_des.enabled &&
                p.moe_des.execution_strategy == "vllm06_fused_tp1_v1" && tp == 1 &&
                p.moe_des.expert_devices.front() == participants.front();
            if (p.moe_des.enabled && p.moe_des.execution_strategy == "rank_grouped_v1") {
                const std::set<std::string> ranks(p.moe_des.expert_devices.begin(),
                                                  p.moe_des.expert_devices.end());
                const auto transfers = 2.L * ranks.size() * p.moe_des.routed_layers_before(p.layers);
                if (transfers > UINT64_MAX - demand_steps_per_call)
                    throw std::runtime_error("DENSE_PRESSURE_EVENT_BUDGET_OVERFLOW");
                demand_steps_per_call += static_cast<uint64_t>(transfers);
            } else if (p.moe_des.enabled && !local_fused_moe) {
                const auto &moe = p.moe_des;
                if (max_rows > std::numeric_limits<uint64_t>::max() / moe.top_k)
                    throw std::runtime_error("DENSE_PRESSURE_EVENT_BUDGET_OVERFLOW");
                const auto assignments = max_rows * moe.top_k;
                const auto admission_tile = moe.expert_capacity_tokens ? 1 : moe.tile_tokens;
                const auto tiles =
                    assignments / admission_tile + (assignments % admission_tile != 0);
                uint64_t maximum_steps_per_tile = 0;
                for (size_t expert = 0; expert < moe.expert_devices.size(); ++expert) {
                    const auto group_size = moe.expert_tp_groups.empty()
                                                ? size_t{1}
                                                : moe.expert_tp_groups[expert].size();
                    uint64_t steps_per_tile = group_size + 1;
                    if (group_size > 1) {
                        if (group_size - 1 >
                            std::numeric_limits<uint64_t>::max() / (2ULL * group_size))
                            throw std::runtime_error("DENSE_PRESSURE_EVENT_BUDGET_OVERFLOW");
                        steps_per_tile += 2ULL * group_size * (group_size - 1);
                    }
                    maximum_steps_per_tile = std::max(maximum_steps_per_tile, steps_per_tile);
                }
                const auto nonempty = std::min<uint64_t>(assignments, moe.expert_devices.size());
                const auto tile_bound = tiles >= assignments - nonempty ? assignments : tiles + nonempty;
                const auto layers = moe.routed_layers_before(p.layers);
                if (tile_bound && maximum_steps_per_tile > UINT64_MAX / tile_bound / layers)
                    throw std::runtime_error("DENSE_PRESSURE_EVENT_BUDGET_OVERFLOW");
                const auto layered_moe_steps = layers * tile_bound * maximum_steps_per_tile;
                if (demand_steps_per_call >
                    std::numeric_limits<uint64_t>::max() - layered_moe_steps)
                    throw std::runtime_error("DENSE_PRESSURE_EVENT_BUDGET_OVERFLOW");
                demand_steps_per_call += layered_moe_steps;
            }
            if (model_calls && demand_steps_per_call > std::numeric_limits<uint64_t>::max() /
                                   model_calls)
                throw std::runtime_error("DENSE_PRESSURE_EVENT_BUDGET_OVERFLOW");
            if (p.parallel_plan.enabled()) {
                const long double extra = static_cast<long double>(model_calls) *
                    ((p.parallel_plan.replicas.front().stages.size()-1)*tp +
                     (p.moe_des.enabled ? p.layers*(tp-1) : 0));
                if(extra > 10000000)throw std::runtime_error("DENSE_PRESSURE_EVENT_BUDGET_OVERFLOW");
                flow_des_transfer_bound = static_cast<uint64_t>(extra);
            }
            flow_des_transfer_bound += model_calls * demand_steps_per_call;
        }
    }
    // P/D copies are emitted by runtime handoff, outside either model lowering
    // path. Each request may copy one physical KV pool per stage/rank once.
    if (parallel_pd) {
        for (const auto &[id, source] : sources) {
            (void)id;
            for (const auto &stage : parallel_replica(p, source).stages) {
                const uint64_t copies = stage.tp_devices.size();
                if (flow_des_transfer_bound > std::numeric_limits<uint64_t>::max() - copies)
                    throw std::runtime_error("DENSE_PRESSURE_EVENT_BUDGET_OVERFLOW");
                flow_des_transfer_bound += copies;
            }
        }
    }
    constexpr uint64_t max_dense_events = kDenseExecutionEventLimit;
    if (max_pressure_intervals > std::numeric_limits<uint64_t>::max() / 2ULL)
        throw std::runtime_error("DENSE_PRESSURE_EVENT_BUDGET_OVERFLOW");
    const auto callback_events_per_transfer = max_pressure_intervals * 2ULL;
    if (flow_des_transfer_bound &&
        flow_des_transfer_bound > std::numeric_limits<uint64_t>::max() /
                                      std::max<uint64_t>(1, callback_events_per_transfer))
        throw std::runtime_error("DENSE_PRESSURE_EVENT_BUDGET_OVERFLOW");
    const auto callback_reserve = flow_des_transfer_bound * callback_events_per_transfer;
    if (!estimate_exceeded) {
        if (callback_reserve > max_dense_events || event_budget > max_dense_events - callback_reserve) {
            // A per-request callback bound can overcount the same shared call
            // exactly as the stage bound above does. Keep the hard DES limit.
            if (!shared_online_budget || !request.request_metrics_only)
                throw std::runtime_error("DENSE_EVENT_BUDGET_EXCEEDED: pressure callbacks included");
            estimate_exceeded = true;
            event_budget = max_dense_events;
        } else {
            event_budget += callback_reserve;
        }
    }
    for (const auto &id : participants)
        if (std::none_of(input.topology.devices.begin(), input.topology.devices.end(),
                         [&](const auto &d) { return d.device_id == id; }))
            throw std::runtime_error("DENSE_TOPOLOGY_DEVICE_MISSING: " + id);
    if (pd && !parallel_pd) {
        const auto &decode_group = multirank_pd ? p.pd_decode_devices
                                                 : std::vector<std::string>{p.pd_decode_device};
        for (const auto &id : decode_group)
            if (std::none_of(input.topology.devices.begin(), input.topology.devices.end(),
                             [&](const auto &d) { return d.device_id == id; }))
                throw std::runtime_error("DENSE_PD_DECODE_DEVICE_MISSING");
    }
    if (p.moe_des.enabled && !p.parallel_plan.enabled()) {
        const long double h = p.hidden_size, b = p.element_bytes;
        const auto routed_layers = p.moe_des.routed_layers_before(p.layers);
        long double local_ffn_width = 0;
        for (uint64_t layer = 0; layer < p.layers; ++layer)
            local_ffn_width += p.moe_des.non_routed_ffn_width(layer);
        std::map<std::string, long double> occupied;
        occupied[participants.front()] =
            (static_cast<long double>(p.attention_weight_elements(1)) * p.layers +
             h * p.moe_des.expert_devices.size() * routed_layers + 3 * h * local_ffn_width +
             2 * h * p.vocab_size) *
                b +
            p.kv_capacity_bytes_per_rank;
        for (size_t expert = 0; expert < p.moe_des.expert_devices.size(); ++expert) {
            const auto group = p.moe_des.expert_tp_groups.empty()
                                   ? std::vector<std::string>{p.moe_des.expert_devices[expert]}
                                   : p.moe_des.expert_tp_groups[expert];
            for (const auto &endpoint : group) {
                if (std::none_of(input.topology.devices.begin(), input.topology.devices.end(),
                                 [&](const auto &d) { return d.device_id == endpoint; }))
                    throw std::runtime_error("MOE_EXPERT_DEVICE_MISSING");
                const auto shard = p.intermediate_size / group.size();
                const auto &quant = p.moe_des.fp8_experts;
                occupied[endpoint] += static_cast<long double>(routed_layers) *
                    (quant.weight_bytes(2 * shard, p.hidden_size, p.element_bytes) +
                     quant.weight_bytes(p.hidden_size, shard, p.element_bytes));
            }
        }
        if(pd)occupied[p.pd_decode_device]=occupied.at(p.pd_prefill_device);
        for (const auto &[endpoint, bytes] : occupied) {
            const bool model_endpoint = endpoint == participants.front() ||
                                        (pd && endpoint == p.pd_decode_device);
            const long double attention =
                p.attention_des.enabled && model_endpoint
                    ? p.attention_des.buffer_capacity_bytes
                    : 0;
            // Source pools are allocated per phase. Fixed PD places only the
            // prefill pools on P and only decode pools on D; colocated execution
            // reserves both, including declared alternative source shapes.
            long double source_scratch = 0;
            if (model_endpoint && !p.tilelang_kernels.empty()) {
                auto local = p;
                if (pd) {
                    const std::string phase = endpoint == p.pd_prefill_device
                                                  ? "prefill" : "decode";
                    local.tilelang_kernels.erase(
                        std::remove_if(local.tilelang_kernels.begin(), local.tilelang_kernels.end(),
                                       [&](const auto &selection) { return selection.phase != phase; }),
                        local.tilelang_kernels.end());
                }
                for (const auto &[pool, capacity] : tilelang_buffer_capacities(local)) {
                    (void)pool;
                    source_scratch += capacity;
                }
            }
            if (bytes + p.moe_des.buffer_capacity_bytes + attention + source_scratch >
                placement_memory_bytes(p, endpoint))
                throw std::runtime_error("MOE_DEVICE_MEMORY_EXCEEDED");
        }
    }
}

} // namespace TileSim::Core::DenseRuntime
