#include "Core/DenseModelExecution.h"
#include "Core/TileLangModelExecution.h"
#include <algorithm>
#include <map>
#include <limits>
#include <array>
#include <set>
#include <stdexcept>
#include <sstream>
namespace TileSim::Core {
std::vector<FragmentResourceIntent>
expand_rank_execution(const DenseExecutionProfile &p, const Runtime::ModelExecutionCall &call,
                      const std::vector<std::string> &participants,
                      const std::vector<FragmentResourceIntent> &plan) {
    if (participants.empty() || p.attention_heads % participants.size())
        throw std::runtime_error("DENSE_RANK_GROUP_INVALID");
    // Legacy rank execution keeps aggregate KV. Multi-rank PD explicitly
    // shards physical KV across rank-local pools while collective semantics
    // remain logical operations.
    std::map<std::string, std::vector<std::string>> lowered;
    std::set<std::string> sharded;
    std::map<std::string, std::string> owners;
    std::vector<FragmentResourceIntent> out;
    std::string previous;
    for (const auto &original : plan) {
        const auto original_id = original.fragment.fragment_id;
        auto dependencies = original.fragment.dependency_fragment_ids;
        if (!previous.empty() && original.fragment.modeling_granularity != "tile" &&
            std::find(dependencies.begin(), dependencies.end(), previous) == dependencies.end())
            dependencies.push_back(previous);
        const bool device = original.device_task.has_value();
        if (device && (original.kv_operation || original.collective_operation))
            throw std::runtime_error("DENSE_RANK_COMPOSITE_RESOURCE_UNSUPPORTED");
        const bool singleton = p.parallel_plan.enabled() && p.moe_des.enabled &&
            (original.fragment.operation_kind.find("::moe_router") != std::string::npos ||
             original.fragment.operation_kind.find("::moe_combine") != std::string::npos);
        const bool rank_kv = !p.pd_decode_devices.empty() && original.kv_operation.has_value();
        const size_t copies = (device && !singleton) || rank_kv ? participants.size() : 1;
        std::vector<std::string> identities;
        for (size_t rank = 0; rank < copies; ++rank) {
            auto intent = original;
            auto &f = intent.fragment;
            f.dependency_fragment_ids.clear();
            for (const auto &dep : dependencies) {
                const auto found = lowered.find(dep);
                if (found == lowered.end())
                    throw std::runtime_error("DENSE_RANK_DEPENDENCY_MISSING");
                auto &target = owners.at(dep) == f.request_id
                                   ? f.dependency_fragment_ids
                                   : intent.scheduling_dependency_fragment_ids;
                if ((device || rank_kv) && sharded.count(dep))
                    target.push_back(found->second.at(rank));
                else
                    target.insert(target.end(), found->second.begin(), found->second.end());
            }
            if (device) {
                f.fragment_id += "/rank" + std::to_string(rank);
                f.local_partition_id += "/rank" + std::to_string(rank);
                auto &task = *intent.device_task;
                task.fragment_id = f.fragment_id;
                task.task_id = f.fragment_id + "::device";
                task.placement_id = participants[rank];
                if (!task.source_program_sha256.empty()) {
                    for (auto &output : intent.buffer_outputs) {
                        output.pool_id = "rank" + std::to_string(rank) + "/" + output.pool_id;
                        for (auto &consumer : output.consumer_fragment_ids)
                            consumer += "/rank" + std::to_string(rank);
                    }
                }
                if (task.kernel_family == "attention_prefill" ||
                    task.kernel_family == "attention_decode") {
                    const auto placement = p.device_placements.find(participants[rank]);
                    const auto &efficiency = placement == p.device_placements.end()
                                                 ? p.kernel_efficiency
                                                 : placement->second.kernel_efficiency;
                    const uint64_t tile = efficiency.enabled ? efficiency.attention_tile_q : 64;
                    task.attention_blocks = 0;
                    for (const auto &id : call.request_ids) {
                        const auto rows = call.token_end.at(id) - call.token_begin.at(id);
                        if (!rows)
                            throw std::runtime_error("DENSE_RANK_EMPTY_WINDOW");
                        task.attention_blocks +=
                            (1 + (rows - 1) / tile) * (p.attention_heads / participants.size());
                    }
                }
            }
            if (rank_kv) {
                if (intent.kv_operation->bytes % participants.size())
                    throw std::runtime_error("DENSE_RANK_KV_BYTES_UNALIGNED");
                f.fragment_id += "/rank" + std::to_string(rank);
                f.local_partition_id += "/rank" + std::to_string(rank);
                auto &kv = *intent.kv_operation;
                kv.schema_version = "tilesim.kv-cache.operation.v2";
                kv.fragment_id = f.fragment_id;
                kv.operation_id = f.fragment_id + "::kv";
                kv.bytes /= participants.size();
                kv.destination_pool = participants[rank];
                const auto found = p.device_placements.find(participants[rank]);
                if (found == p.device_placements.end())
                    throw std::runtime_error("DENSE_RANK_KV_PROFILE_MISSING");
                kv.destination = {participants[rank], participants[rank], participants[rank],
                                  found->second.profile_id};
            }
            identities.push_back(f.fragment_id);
            out.push_back(std::move(intent));
        }
        if (!lowered.emplace(original_id, std::move(identities)).second)
            throw std::runtime_error("DENSE_RANK_DUPLICATE_FRAGMENT");
        owners.emplace(original_id, original.fragment.request_id);
        if ((device && !singleton) || rank_kv)
            sharded.insert(original_id);
        previous = original_id;
    }
    if (!p.tilelang_kernels.empty()) apply_tilelang_rank_costs(p, out);
    for (auto &intent : out)
        intent.expected_fragment_count_for_call = out.size();
    return out;
}

uint64_t tilelang_output_slice_count(const TileLangSelection &selection) {
    const auto base=parse_tilelang_kernel_program(selection.program);
    if(selection.rank_programs.empty())return base.tiles;
    std::set<uint64_t> rows{0,base.M},columns{0,base.N};
    for(const auto &[rank,encoded]:selection.rank_programs) {
        (void)rank;const auto g=parse_tilelang_kernel_program(encoded);
        if(g.M!=base.M || g.N!=base.N || g.K!=base.K)
            throw std::runtime_error("TILELANG_RANK_PROGRAM_LOGICAL_SHAPE_MISMATCH");
        for(uint64_t r=0;r<g.M;r+=g.BM)rows.insert(r);
        for(uint64_t c=0;c<g.N;c+=g.BN)columns.insert(c);
    }
    return (rows.size()-1)*(columns.size()-1);
}

namespace {
// Compile a finite, timing-free admission certificate. Actual leases remain in the DES owner.
void certify_output_windows(const TileLangSelection &selection,
                            const std::map<std::string,TileLangProgram> &programs,
                            std::map<std::string,FragmentResourceIntent> &merged) {
    std::map<std::string,std::vector<std::string>> groups;
    for(const auto &[id,v]:merged)if(v.device_task && v.device_task->source_selection_id==selection.id &&
                                   v.device_task->source_operation_kind=="store")
        groups[v.device_task->source_operator_instance].push_back(id);
    for(const auto &[instance,ids]:groups) {
        (void)instance;
        if(ids.size()>2048)throw std::runtime_error("TILELANG_OUTPUT_WINDOW_PLANNING_BUDGET");
        const std::set<std::string> producers(ids.begin(),ids.end());
        std::map<std::string,std::map<uint64_t,std::string>> ordered;
        std::map<std::string,uint64_t> capacities;
        for(const auto &id:ids) {
            const auto &v=merged.at(id);const auto &task=*v.device_task;const auto &g=programs.at(task.placement_id);
            const auto &tile=g.tasks.at(g.ops.at(task.source_operation_id).task);
            if(v.buffer_outputs.size()!=1)throw std::runtime_error("TILELANG_OUTPUT_WINDOW_SCOPE");
            const auto &lease=v.buffer_outputs.front();
            if(!ordered[lease.pool_id].emplace(tile.iteration,id).second)
                throw std::runtime_error("TILELANG_OUTPUT_WINDOW_SOURCE_ORDER");
            capacities[lease.pool_id]=selection.output_buffer_slots*lease.bytes;
        }
        struct Slot { std::string owner;bool busy=false; };
        std::map<std::string,std::vector<Slot>> slots;
        std::map<std::string,std::string> successor;
        std::set<std::string> ready;
        for(const auto &[pool,sequence]:ordered) {
            slots[pool].resize(std::min<uint64_t>(selection.output_buffer_slots,sequence.size()));
            std::string previous;uint64_t expected=0;
            for(const auto &[iteration,id]:sequence) {
                if(iteration!=expected++)throw std::runtime_error("TILELANG_OUTPUT_WINDOW_SOURCE_ORDER");
                if(previous.empty())ready.insert(id);else successor[previous]=id;
                previous=id;
            }
        }
        std::map<std::string,size_t> remaining_parents,remaining_consumers;
        for(const auto &id:ids) {
            const auto &lease=merged.at(id).buffer_outputs.front();remaining_consumers[id]=lease.consumer_fragment_ids.size();
            for(const auto &c:lease.consumer_fragment_ids)if(!remaining_parents.count(c)) {
                const auto &consumer=merged.at(c);
                if(!consumer.collective_operation || consumer.fragment.dependency_fragment_ids.size()!=2)
                    throw std::runtime_error("TILELANG_OUTPUT_WINDOW_CONSUMER_SCOPE");
                for(const auto &parent:consumer.fragment.dependency_fragment_ids)
                    if(!producers.count(parent))throw std::runtime_error("TILELANG_OUTPUT_WINDOW_CONSUMER_SCOPE");
                remaining_parents[c]=2;
            }
        }
        Execution::FragmentBufferState proof(capacities);
        std::map<std::string,std::pair<std::string,size_t>> locations;
        std::map<std::string,std::vector<std::string>> gates;
        std::set<std::string> produced,consumed;std::string previous;
        while(produced.size()<ids.size()) {
            std::string chosen;size_t index=0;
            for(const auto &candidate:ready) {
                const auto &pool=merged.at(candidate).buffer_outputs.front().pool_id;
                const auto &available=slots.at(pool);
                size_t free_slot=available.size();
                for(size_t i=0;i<available.size();++i)if(!available[i].busy) {
                    if(free_slot==available.size())free_slot=i;
                    // Fill an unused slot before adding an avoidable previous-owner ACK gate.
                    if(available[i].owner.empty()){free_slot=i;break;}
                }
                if(free_slot<available.size()){chosen=candidate;index=free_slot;break;}
            }
            if(chosen.empty()) {
                std::ostringstream detail;detail<<"TILELANG_OUTPUT_WINDOW_NOT_PROVEN";size_t shown=0;
                for(const auto &blocked:ready) {
                    if(shown++==2)break;
                    const auto &pool=merged.at(blocked).buffer_outputs.front().pool_id;
                    detail<<"; blocked="<<blocked<<" pool="<<pool;
                    for(const auto &slot:slots.at(pool))if(slot.busy) {
                        detail<<" held="<<slot.owner;
                        for(const auto &c:merged.at(slot.owner).buffer_outputs.front().consumer_fragment_ids)
                            if(!consumed.count(c))for(const auto &parent:merged.at(c).fragment.dependency_fragment_ids)
                                if(!produced.count(parent))detail<<" consumer="<<c<<" needs="<<parent;
                        break;
                    }
                }
                throw std::runtime_error(detail.str());
            }
            const auto &lease=merged.at(chosen).buffer_outputs.front();auto &slot=slots.at(lease.pool_id).at(index);
            if(!previous.empty())gates[chosen].push_back(previous);
            // Reuse a virtual slot only after its previous real store's complete consumer set.
            if(!slot.owner.empty()) {
                const auto &acks=merged.at(slot.owner).buffer_outputs.front().consumer_fragment_ids;
                gates[chosen].insert(gates[chosen].end(),acks.begin(),acks.end());
            }
            if(!proof.acquire(chosen,merged.at(chosen).buffer_outputs))
                throw std::runtime_error("TILELANG_OUTPUT_WINDOW_CERTIFICATE_INVALID");
            slot.owner=chosen;slot.busy=true;locations[chosen]={lease.pool_id,index};
            produced.insert(chosen);ready.erase(chosen);previous=chosen;
            if(successor.count(chosen))ready.insert(successor.at(chosen));
            for(const auto &c:lease.consumer_fragment_ids)if(--remaining_parents.at(c)==0) {
                proof.complete_consumer(c);consumed.insert(c);
                for(const auto &parent:merged.at(c).fragment.dependency_fragment_ids)
                    if(--remaining_consumers.at(parent)==0) {
                        const auto &at=locations.at(parent);slots.at(at.first).at(at.second).busy=false;
                    }
            }
        }
        if(!proof.empty())throw std::runtime_error("TILELANG_OUTPUT_WINDOW_CERTIFICATE_INVALID");
        // Publish no partial plan when a group cannot be certified.
        for(const auto &[id,dependencies]:gates) {
            auto &target=merged.at(id).scheduling_dependency_fragment_ids;
            target.insert(target.end(),dependencies.begin(),dependencies.end());
        }
    }
}

// Only committed global-memory rectangles are shared here; accumulator leases stay rank-private.
void refine_rank_outputs(const DenseExecutionProfile &p,const Runtime::ModelExecutionCall &call,
                         const std::vector<std::string> &participants,
                         const std::vector<FragmentResourceIntent> &operators,
                         std::map<std::string,FragmentResourceIntent> &merged) {
    std::map<std::string,std::vector<std::string>> aliases;
    for(const auto &selection:p.tilelang_kernels) {
        const auto phase=call.phase==Runtime::ModelCallPhase::Prefill ? "prefill" : "decode";
        if(selection.rank_programs.empty() || selection.phase!=phase || selection.output_policy!="tile_ready_allreduce")continue;
        if(call.request_ids.size()!=1)throw std::runtime_error("TILELANG_DISTINCT_PROGRESSIVE_SINGLE_REQUEST_REQUIRED");
        for(const auto &original:operators) {
            if(!original.device_task)continue;
            const auto &instance=original.fragment.operation_kind;
            std::array<std::map<std::pair<uint64_t,uint64_t>,const FragmentResourceIntent *>,2> stores;
            std::array<std::array<uint64_t,2>,2> blocks{};
            std::array<std::string,2> programs;
            uint64_t M=0,N=0;
            for(const auto &[id,intent]:merged) {
                (void)id;
                if(!intent.device_task)continue;
                const auto &task=*intent.device_task;
                if(task.source_selection_id!=selection.id || task.source_operator_instance!=instance ||
                   task.source_operation_kind!="store")continue;
                const auto rank=std::find(participants.begin(),participants.end(),task.placement_id)-participants.begin();
                if(rank>=2)throw std::runtime_error("TILELANG_OUTPUT_CONTRIBUTION_RANK");
                const auto &f=intent.fragment;
                if(f.tensor_shape.size()!=2 || f.tensor_offset.size()!=2 || f.tensor_extent.size()!=2)
                    throw std::runtime_error("TILELANG_OUTPUT_RECTANGLE_INVALID");
                const auto m=f.tensor_shape[0],n=f.tensor_shape[1],r=f.tensor_offset[0],c=f.tensor_offset[1];
                const auto h=f.tensor_extent[0],w=f.tensor_extent[1];
                if(!m || !n || !h || !w || r>=m || c>=n || h>m-r || w>n-c || r%h || c%w || m%h || n%w)
                    throw std::runtime_error("TILELANG_OUTPUT_RECTANGLE_INVALID");
                if(!M){M=m;N=n;}
                if(M!=m || N!=n)throw std::runtime_error("TILELANG_OUTPUT_SHAPE_MISMATCH");
                if(!blocks[rank][0]){blocks[rank]={h,w};programs[rank]=task.source_program_sha256;}
                if(blocks[rank]!=std::array<uint64_t,2>{h,w} || programs[rank]!=task.source_program_sha256 ||
                   !stores[rank].emplace(std::make_pair(r,c),&intent).second)
                    throw std::runtime_error("TILELANG_OUTPUT_OVERLAPPING_CONTRIBUTION");
            }
            if(!M)continue; // This selection does not own this operator instance.
            for(size_t rank=0;rank<2;++rank)
                if(!blocks[rank][0] || stores[rank].size()!=(M/blocks[rank][0])*(N/blocks[rank][1]))
                    throw std::runtime_error("TILELANG_OUTPUT_CONTRIBUTION_COVERAGE");
            const FragmentResourceIntent *consumer=nullptr;
            for(const auto &candidate:operators)
                if(candidate.collective_operation && candidate.fragment.dependency_fragment_ids==
                   std::vector<std::string>{original.fragment.fragment_id}) {
                    if(consumer)throw std::runtime_error("TILELANG_OUTPUT_MULTIPLE_CONSUMERS_UNSUPPORTED");
                    consumer=&candidate;
                }
            if(!consumer || consumer->collective_operation->collective_type!="allreduce" ||
               M>std::numeric_limits<uint64_t>::max()/N ||
               M*N>std::numeric_limits<uint64_t>::max()/p.element_bytes ||
               consumer->collective_operation->message_bytes!=M*N*p.element_bytes)
                throw std::runtime_error("TILELANG_OUTPUT_COLLECTIVE_SHAPE_MISMATCH");
            const auto target=merged.find(consumer->fragment.fragment_id);
            if(target==merged.end() || !target->second.scheduling_dependency_fragment_ids.empty())
                throw std::runtime_error("TILELANG_OUTPUT_SHARED_CONSUMER_SCOPE");
            const auto prototype=target->second;
            std::set<uint64_t> row_set{0,M},column_set{0,N};
            for(size_t rank=0;rank<2;++rank)
                for(const auto &[offset,intent]:stores[rank]) {
                    row_set.insert(offset.first);row_set.insert(offset.first+intent->fragment.tensor_extent[0]);
                    column_set.insert(offset.second);column_set.insert(offset.second+intent->fragment.tensor_extent[1]);
                }
            if(row_set.size()-1>100000/(column_set.size()-1))throw std::runtime_error("TILELANG_OUTPUT_REFINEMENT_BUDGET");
            const size_t slices=(row_set.size()-1)*(column_set.size()-1);
            // Replace one existing consumer, including all prior refinements in the same call.
            if(merged.size()-1>100000-slices)throw std::runtime_error("TILELANG_MODEL_FRAGMENT_BUDGET");
            const std::vector<uint64_t> rows(row_set.begin(),row_set.end()),columns(column_set.begin(),column_set.end());
            auto &outputs=aliases[consumer->fragment.fragment_id];
            for(size_t r=0;r+1<rows.size();++r)for(size_t c=0;c+1<columns.size();++c) {
                auto intent=prototype;auto &f=intent.fragment;
                const auto suffix="/output_slice"+std::to_string(outputs.size());
                f.fragment_id+=suffix;f.local_partition_id+=suffix;f.modeling_granularity="tile";
                f.tensor_shape={M,N};f.tensor_offset={rows[r],columns[c]};
                f.tensor_extent={rows[r+1]-rows[r],columns[c+1]-columns[c]};
                f.partition_reference="tilelang-output-common-refinement.v1:"+programs[0]+":"+programs[1];
                f.dependency_fragment_ids.clear();
                for(size_t rank=0;rank<2;++rank) {
                    const auto key=std::make_pair(rows[r]/blocks[rank][0]*blocks[rank][0],
                                                  columns[c]/blocks[rank][1]*blocks[rank][1]);
                    const auto found=stores[rank].find(key);
                    if(found==stores[rank].end())throw std::runtime_error("TILELANG_OUTPUT_CONTRIBUTION_COVERAGE");
                    f.dependency_fragment_ids.push_back(found->second->fragment.fragment_id);
                }
                auto &op=*intent.collective_operation;
                op.fragment_id=f.fragment_id;op.collective_id=f.fragment_id+"::collective";
                op.message_bytes=f.tensor_extent[0]*f.tensor_extent[1]*p.element_bytes;
                outputs.push_back(f.fragment_id);
                if(!merged.emplace(f.fragment_id,std::move(intent)).second)
                    throw std::runtime_error("TILELANG_OUTPUT_DUPLICATE_SLICE");
            }
            merged.erase(target);
        }
    }
    for(auto &[id,intent]:merged) {
        (void)id;
        const auto rewrite=[&](auto &parents){
            std::vector<std::string> result;
            for(const auto &parent:parents) {
                const auto alias=aliases.find(parent);
                if(alias==aliases.end())result.push_back(parent);
                else result.insert(result.end(),alias->second.begin(),alias->second.end());
            }
            parents=std::move(result);
        };
        rewrite(intent.fragment.dependency_fragment_ids);rewrite(intent.scheduling_dependency_fragment_ids);
    }
}
} // namespace

// Independently lower each rank, then join only shared resource operations.
// A collective receives the union of both real local completion frontiers;
// different partition counts never imply a positional one-to-one pairing.
std::vector<FragmentResourceIntent>
expand_distinct_rank_programs(const DenseExecutionProfile &p, const Runtime::ModelExecutionCall &call,
                             const std::vector<std::string> &participants,
                             const std::vector<FragmentResourceIntent> &operators) {
    if (!p.explicit_rank_execution || participants.size()!=2 || participants[0]==participants[1] ||
        p.attention_heads%participants.size())
        throw std::runtime_error("TILELANG_RANK_PROGRAM_COVERAGE_REQUIRED");
    std::map<std::string,FragmentResourceIntent> merged;
    for(size_t rank=0;rank<participants.size();++rank) {
        auto local=p;
        for(auto &selection:local.tilelang_kernels) if(!selection.rank_programs.empty()) {
            if(!selection.rank_programs.count(participants[rank]))
                throw std::runtime_error("TILELANG_RANK_PROGRAM_COVERAGE_REQUIRED");
            selection.program=selection.rank_programs.at(participants[rank]);
            // Only distinct programs need the common range join below.
            selection.output_policy="operator_barrier";
            selection.rank_programs.clear();
        }
        const auto expanded=expand_tilelang_model_kernels(local,call,operators);
        std::set<std::string> devices;
        std::map<std::string,std::string> owners;
        for(const auto &intent:expanded) {
            if(intent.device_task)devices.insert(intent.fragment.fragment_id);
            owners.emplace(intent.fragment.fragment_id,intent.fragment.request_id);
        }
        const auto suffix="/rank"+std::to_string(rank);
        std::string previous;
        for(auto intent:expanded) {
            auto &fragment=intent.fragment;
            const auto original_id=fragment.fragment_id;
            auto parents=fragment.dependency_fragment_ids;
            if(!previous.empty() && fragment.modeling_granularity!="tile" &&
               std::find(parents.begin(),parents.end(),previous)==parents.end())parents.push_back(previous);
            fragment.dependency_fragment_ids.clear();
            for(const auto &parent:parents) {
                if(!owners.count(parent))throw std::runtime_error("DENSE_RANK_DEPENDENCY_MISSING");
                auto &target=owners.at(parent)==fragment.request_id ? fragment.dependency_fragment_ids
                    : intent.scheduling_dependency_fragment_ids;
                target.push_back(parent+(devices.count(parent)?suffix:""));
            }
            if(intent.device_task) {
                if(intent.kv_operation||intent.collective_operation)
                    throw std::runtime_error("DENSE_RANK_COMPOSITE_RESOURCE_UNSUPPORTED");
                fragment.fragment_id+=suffix;fragment.local_partition_id+=suffix;
                auto &task=*intent.device_task;
                task.fragment_id=fragment.fragment_id;task.task_id=fragment.fragment_id+"::device";
                task.placement_id=participants[rank];
                if(!task.source_program_sha256.empty()) {
                    task.stream_id=fragment.fragment_id;
                    for(auto &output:intent.buffer_outputs) {
                        output.pool_id="rank"+std::to_string(rank)+"/"+output.pool_id;
                        for(auto &consumer:output.consumer_fragment_ids)consumer+=suffix;
                    }
                }
                if(task.kernel_family=="attention_prefill" || task.kernel_family=="attention_decode") {
                    const uint64_t tile=p.kernel_efficiency.enabled?p.kernel_efficiency.attention_tile_q:64;
                    task.attention_blocks=0;
                    for(const auto &id:call.request_ids) {
                        const auto rows=call.token_end.at(id)-call.token_begin.at(id);
                        if(!rows)throw std::runtime_error("DENSE_RANK_EMPTY_WINDOW");
                        task.attention_blocks+=(1+(rows-1)/tile)*(p.attention_heads/participants.size());
                    }
                }
            }
            auto [it,inserted]=merged.emplace(fragment.fragment_id,intent);
            if(!inserted) {
                if(intent.device_task || it->second.device_task)
                    throw std::runtime_error("DENSE_RANK_DUPLICATE_FRAGMENT");
                auto &dependencies=it->second.fragment.dependency_fragment_ids;
                dependencies.insert(dependencies.end(),fragment.dependency_fragment_ids.begin(),fragment.dependency_fragment_ids.end());
                auto &scheduling=it->second.scheduling_dependency_fragment_ids;
                scheduling.insert(scheduling.end(),intent.scheduling_dependency_fragment_ids.begin(),intent.scheduling_dependency_fragment_ids.end());
            }
            previous=original_id;
            if(merged.size()>100000)throw std::runtime_error("TILELANG_MODEL_FRAGMENT_BUDGET");
        }
    }
    refine_rank_outputs(p,call,participants,operators,merged);
    // Output storage leases belong to execution, not Fabric's native network credits.
    for(const auto &selection:p.tilelang_kernels) {
        if(!selection.output_buffer_slots)continue;
        std::map<std::string,TileLangProgram> programs;
        for(const auto &[rank,encoded]:selection.rank_programs)
            programs.emplace(rank,parse_tilelang_kernel_program(encoded));
        for(auto &[fragment_id,intent]:merged) {
            (void)fragment_id;
            if(!intent.device_task)continue;
            const auto &task=*intent.device_task;
            if(task.source_selection_id!=selection.id || task.source_operation_kind!="store")continue;
            const auto &g=programs.at(task.placement_id);const auto &op=g.ops.at(task.source_operation_id);
            const auto &tile=g.tasks.at(op.task);
            const auto rank=std::find(participants.begin(),participants.end(),task.placement_id)-participants.begin();
            if(static_cast<size_t>(rank)>=participants.size() || !intent.buffer_outputs.empty())
                throw std::runtime_error("TILELANG_OUTPUT_BUFFER_OWNER_INVALID");
            Execution::FragmentBufferOutput lease;
            lease.pool_id="rank"+std::to_string(rank)+"/tilelang/"+selection.id+"/w"+std::to_string(tile.worker)+"/output";
            lease.bytes=g.BM*g.BN*2;uint64_t covered=0;
            for(const auto &[consumer_id,consumer]:merged) {
                (void)consumer_id;
                if(!consumer.collective_operation)continue;
                const auto &parents=consumer.fragment.dependency_fragment_ids;
                if(std::find(parents.begin(),parents.end(),intent.fragment.fragment_id)==parents.end())continue;
                lease.consumer_fragment_ids.push_back(consumer.fragment.fragment_id);
                covered+=consumer.collective_operation->message_bytes;
            }
            if(lease.consumer_fragment_ids.empty() || covered!=lease.bytes)
                throw std::runtime_error("TILELANG_OUTPUT_BUFFER_CONSUMER_COVERAGE_INVALID");
            intent.buffer_outputs.push_back(std::move(lease));
        }
        if(selection.output_admission_policy=="safe_window_v1")
            certify_output_windows(selection,programs,merged);
    }
    // Restore a deterministic topological order for the existing execution host.
    std::map<std::string,size_t> indegree;
    std::map<std::string,std::vector<std::string>> followers;
    for(auto &[id,intent]:merged) {
        auto unique=[](auto &items){std::sort(items.begin(),items.end());items.erase(std::unique(items.begin(),items.end()),items.end());};
        unique(intent.fragment.dependency_fragment_ids);unique(intent.scheduling_dependency_fragment_ids);
        std::set<std::string> parents(intent.fragment.dependency_fragment_ids.begin(),intent.fragment.dependency_fragment_ids.end());
        parents.insert(intent.scheduling_dependency_fragment_ids.begin(),intent.scheduling_dependency_fragment_ids.end());
        indegree[id]=parents.size();
        for(const auto &parent:parents) {
            if(!merged.count(parent))throw std::runtime_error("DENSE_RANK_DEPENDENCY_MISSING");
            followers[parent].push_back(id);
        }
    }
    std::set<std::string> ready;
    for(const auto &[id,n]:indegree)if(!n)ready.insert(id);
    std::vector<FragmentResourceIntent> out;
    while(!ready.empty()) {
        const auto id=*ready.begin();ready.erase(ready.begin());
        out.push_back(std::move(merged.at(id)));
        for(const auto &next:followers[id])if(--indegree.at(next)==0)ready.insert(next);
    }
    if(out.size()!=merged.size())throw std::runtime_error("TILELANG_RANK_PROGRAM_CYCLE");
    apply_tilelang_rank_costs(p,out);
    for(auto &intent:out)intent.expected_fragment_count_for_call=out.size();
    return out;
}
} // namespace TileSim::Core
