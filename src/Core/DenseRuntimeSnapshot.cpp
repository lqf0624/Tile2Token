#include "DenseRuntimeSnapshot.h"
#include "DenseArchiveBuildVersion.h"
#include "Core/DenseStateArchive.h"
#include "Core/DenseModelExecution.h"
#include "Core/Sha256.h"
#include <algorithm>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <unistd.h>

namespace TileSim::Core {

namespace {
constexpr const char *dense_file_schema="tilesim.dense-joint.snapshot.v1";
std::string read_dense_file(const std::string &path) {
    if(!std::filesystem::is_regular_file(path))throw std::runtime_error("DENSE_SNAPSHOT_FILE_INVALID");
    std::ifstream file(path,std::ios::binary|std::ios::ate);
    if(!file || file.tellg()<0 || static_cast<uint64_t>(file.tellg())>DenseArchive::Archive::limit)
        throw std::runtime_error("DENSE_SNAPSHOT_FILE_INVALID");
    std::string data(static_cast<size_t>(file.tellg()),'\0');file.seekg(0);file.read(data.data(),static_cast<std::streamsize>(data.size()));
    if(!file)throw std::runtime_error("DENSE_SNAPSHOT_FILE_TRUNCATED");
    const auto prefix=std::string(dense_file_schema)+"\n";
    if(data.compare(0,prefix.size(),prefix)!=0)throw std::runtime_error("DENSE_SNAPSHOT_SCHEMA_MISMATCH");
    if(data.size()<prefix.size()+65 || data[prefix.size()+64]!='\n')throw std::runtime_error("DENSE_SNAPSHOT_FILE_TRUNCATED");
    auto payload=data.substr(prefix.size()+65);
    if(Core::sha256_content(payload)!=data.substr(prefix.size(),64))throw std::runtime_error("DENSE_SNAPSHOT_CHECKSUM_MISMATCH");
    return payload;
}
}
void save_dense_snapshot_file(const std::shared_ptr<const DenseRuntimeSnapshot> &snapshot,const std::string &path,const std::function<void()> &before_publish) {
    if(!snapshot || !snapshot->encode)throw std::runtime_error("DENSE_SNAPSHOT_NO_PERSISTENT_STATE");
    const auto payload=snapshot->encode(*snapshot);
    const std::string data=std::string(dense_file_schema)+"\n"+Core::sha256_content(payload)+"\n"+payload;
    if(data.size()>DenseArchive::Archive::limit)throw std::runtime_error("DENSE_SNAPSHOT_FILE_SIZE_LIMIT");
    const std::string temporary=path+".partial."+std::to_string(::getpid());
    int fd=::open(temporary.c_str(),O_WRONLY|O_CREAT|O_EXCL,0600);
    if(fd<0)throw std::runtime_error("DENSE_SNAPSHOT_WRITE_OPEN_FAILED");
    try {
        size_t offset=0;while(offset<data.size()){const auto n=::write(fd,data.data()+offset,data.size()-offset);if(n<=0)throw std::runtime_error("DENSE_SNAPSHOT_WRITE_FAILED");offset+=static_cast<size_t>(n);}
        if(::fsync(fd)!=0)throw std::runtime_error("DENSE_SNAPSHOT_FLUSH_FAILED");
        if(::close(fd)!=0){fd=-1;throw std::runtime_error("DENSE_SNAPSHOT_CLOSE_FAILED");}fd=-1;
        if(before_publish)before_publish();
        // Atomic no-clobber publication: existing snapshots are never replaced.
        if(::link(temporary.c_str(),path.c_str())!=0)throw std::runtime_error("DENSE_SNAPSHOT_PUBLISH_FAILED");
        ::unlink(temporary.c_str());
    } catch(...) {if(fd>=0)::close(fd);::unlink(temporary.c_str());throw;}
}

namespace DenseRuntime {
namespace {

void archive_owners(DenseArchive::Archive &archive, SavedOwners &v, bool parallel_owners) {
    std::string schema="ranked-dense-owners/2";archive(schema);
    if(schema!="ranked-dense-owners/2")throw std::runtime_error("DENSE_SNAPSHOT_OWNER_SCHEMA_MISMATCH");
    const auto section=[&](const char *expected,auto &owner) {
        std::string tag=expected;archive(tag);
        if(tag!=expected)throw std::runtime_error(std::string("DENSE_SNAPSHOT_REQUIRED_OWNER_MISSING: ")+expected);
        archive(owner);
    };
    section("physical_owners",std::get<0>(v));
    section("runtime",std::get<1>(v));
    section("accumulated_results",std::get<2>(v));
    section("source_facts",std::get<3>(v));
    section("allocated_requests",std::get<7>(v));
    section("pd_handoff_calls",std::get<8>(v));
    section("model_calls",std::get<20>(v));
    section("execution_stages",std::get<21>(v));
    section("stage_locations",std::get<22>(v));
    section("stage_dependencies",std::get<23>(v));
    section("remaining_stages",std::get<24>(v));
    section("stage_successors",std::get<25>(v));
    section("completed_stages",std::get<26>(v));
    section("buffers",std::get<27>(v));
    section("buffer_waiters",std::get<28>(v));
    section("buffer_ready_times",std::get<29>(v));
    section("demand_stage",std::get<30>(v));
    section("pending_counts",std::get<31>(v));
    section("network_demands",std::get<32>(v));
    section("demand_calls",std::get<33>(v));
    section("pressure_scopes",std::get<34>(v));
    section("pressure_requests",std::get<35>(v));
    section("committed_feedback",std::get<36>(v));
    section("pending_arrivals",std::get<37>(v));
    section("event_sequence",std::get<43>(v));
    section("network_reservations",std::get<44>(v));
    section("pd_completed_handoffs",std::get<45>(v));
    section("pd_pending_pressure_triggers",std::get<46>(v));
    section("pd_active_pressure_domains",std::get<47>(v));
    section("pd_pressure_blocked_requests",std::get<48>(v));
    if (parallel_owners) {
        section("parallel_stage_allocations",std::get<49>(v));
        section("consumed_partition_windows",std::get<4>(v));
        section("prefix_sources_ready",std::get<9>(v));
        section("prefix_index",std::get<10>(v));
        section("prefix_results",std::get<12>(v));
        section("prefix_tail_budget",std::get<13>(v));
        section("prefix_ready_inputs",std::get<18>(v));
        section("prefix_waiting",std::get<19>(v));
    }

}

} // namespace

void validate_owners(SavedOwners &v, const DesCheckpoint &checkpoint, const Plan &plan,
                     const std::map<std::string, uint64_t> &buffer_capacities) {
    const auto &p = plan.p;
    const auto tp = plan.tp;
    const auto &kv = plan.kv;
    const auto &sources = plan.sources;
    checked(std::get<0>(v).check_resource_invariants().result);
    const auto &saved_calls=std::get<20>(v);const auto &saved_stages=std::get<21>(v);
    const auto &locations=std::get<22>(v);const auto &remaining=std::get<24>(v);const auto &done=std::get<26>(v);
    for(const auto &r:std::get<1>(v).snapshot())
        if(!r.outstanding_call_id.empty() && !saved_calls.count(r.outstanding_call_id))
            throw std::runtime_error("DENSE_SNAPSHOT_RUNTIME_CALL_MISSING");
    for(const auto &[id,where]:locations)
        if(!saved_stages.count(where.first) || where.second>=saved_stages.at(where.first).size() || saved_stages.at(where.first)[where.second].fragment.fragment_id!=id)
            throw std::runtime_error("DENSE_SNAPSHOT_STAGE_LOCATION_INVALID");
    for(const auto &[call,items]:saved_stages) {
        uint64_t unfinished=0;for(const auto &stage:items)if(!done.count(stage.fragment.fragment_id))++unfinished;
        if(!saved_calls.count(call) || !remaining.count(call) || remaining.at(call)!=unfinished)
            throw std::runtime_error("DENSE_SNAPSHOT_STAGE_COUNT_INVALID");
    }
    if(p.parallel_plan.enabled()) {
        std::map<std::string,uint64_t> planned;
        const auto charge=[&](const std::string& request_id,const std::string& pool,uint64_t bytes) {
            const auto key=std::to_string(request_id.size())+":"+request_id+"::pool::"+pool;
            auto& value=planned[key];
            if(bytes>UINT64_MAX-value)throw std::runtime_error("DENSE_SNAPSHOT_PARALLEL_ALLOCATION_OVERFLOW");
            value+=bytes;
        };
        for(const auto& [_,items]:saved_stages)for(const auto& stage:items)
            if(stage.kv_operation && (stage.kv_operation->kind==Memory::KVOperationKind::Allocate || stage.kv_operation->kind==Memory::KVOperationKind::Grow))
                charge(stage.kv_operation->request_id,stage.kv_operation->destination_pool,stage.kv_operation->bytes);
        for(const auto& op:std::get<2>(v).resource_semantic_report.operations)
            if(op.contract.operation_id.rfind("prefix_acquire::",0)==0 && op.operation_kind=="allocate")
                charge(op.attributes.at("request_id"),op.attributes.at("destination_pool"),op.contract.bytes);
        auto actual=std::get<49>(v);
        for(auto i=actual.begin();i!=actual.end();)if(!i->second)i=actual.erase(i);else ++i;
        if(actual!=planned)throw std::runtime_error("DENSE_SNAPSHOT_PARALLEL_ALLOCATION_MISMATCH");
    }
    std::set<std::string> completed;
    for(const auto &e:checkpoint.committed_events)
        if(e.event.event_time_ps>checkpoint.logical_time_ps || !completed.insert(e.event.event_id).second)
            throw std::runtime_error("DENSE_SNAPSHOT_LEDGER_INVALID");
    if(completed!=std::set<std::string>(checkpoint.completed_event_ids.begin(),checkpoint.completed_event_ids.end()) || completed.size()!=checkpoint.completed_event_ids.size())
        throw std::runtime_error("DENSE_SNAPSHOT_COMPLETED_ID_INVALID");
    std::set<std::string> pending_ids;
    for(const auto &e:checkpoint.pending_events)
        if(completed.count(e.event.event_id) || !pending_ids.insert(e.event.event_id).second)
            throw std::runtime_error("DENSE_SNAPSHOT_PENDING_ID_INVALID");
    if(!p.tilelang_kernels.empty()) {
        // Re-lower immutable model calls to verify the saved graph; no event handler or service is run.
        std::map<std::string,uint64_t> versions;uint64_t last_time=0;
        for(const auto& e:checkpoint.committed_events){if(e.event.event_time_ps<last_time)throw std::runtime_error("TILELANG_JOINT_CAUSAL_TIME_MISMATCH");last_time=e.event.event_time_ps;++versions[e.event.subject_id];}
        if(last_time!=checkpoint.logical_time_ps || versions!=checkpoint.subject_versions)throw std::runtime_error("TILELANG_JOINT_LEDGER_VERSION_MISMATCH");
        for(const auto& e:checkpoint.pending_events)if(e.event.event_time_ps<last_time)throw std::runtime_error("TILELANG_JOINT_PENDING_TIME_MISMATCH");
        DenseArchive::Archive source_expected,source_actual;auto immutable_sources=sources;auto saved_sources=std::get<3>(v);
        source_expected(immutable_sources);source_actual(saved_sources);
        if(source_expected.bytes!=source_actual.bytes)throw std::runtime_error("TILELANG_JOINT_SOURCE_FACTS_MISMATCH");
        std::map<std::string,const FragmentResourceIntent*> all;
        std::map<std::string,S4::DeviceResourceTask> tasks;
        std::map<std::string,uint64_t> submitted,completed_times,granted,ready_times;
        std::vector<BufferWait> ready_order;
        std::map<std::string,std::vector<const SimulationEventIngressRecord*>> pending_completion;
        for(const auto& e:checkpoint.committed_events){
            if(e.event.event_kind=="stage_ready"){
                if(!ready_times.emplace(e.event.subject_id,e.event.event_time_ps).second)throw std::runtime_error("TILELANG_JOINT_DUPLICATE_READY");
                ready_order.push_back({e.event.subject_id,e.event.event_id,e.event.event_time_ps});
            }
            auto* target=e.event.event_kind=="stage_submit"?&submitted:e.event.event_kind=="stage_complete"?&completed_times:e.event.event_kind=="buffer_grant"?&granted:nullptr;
            if(target && !target->emplace(e.event.subject_id,e.event.event_time_ps).second)throw std::runtime_error("TILELANG_JOINT_DUPLICATE_TRANSITION");
        }
        for(const auto& e:checkpoint.pending_events){
            if(e.event.event_kind=="stage_complete")pending_completion[e.event.subject_id].push_back(&e);
            if(e.event.event_kind=="buffer_grant")granted.emplace(e.event.subject_id,e.event.event_time_ps);
        }
        if(done!=[&](){std::set<std::string> s;for(const auto& [id,t]:completed_times){(void)t;s.insert(id);}return s;}())
            throw std::runtime_error("TILELANG_JOINT_COMPLETION_SET_MISMATCH");
        std::map<std::string,std::vector<std::string>> expected_successors;
        std::map<std::string,std::vector<Execution::FragmentBufferOutput>> live;
        std::map<std::string,uint64_t> peaks;
        for(const auto& [call_id,items]:saved_stages){
            const auto& call=saved_calls.at(call_id);const auto& request_sources=std::get<3>(v);
            std::map<std::string,uint64_t> before;
            const uint64_t stride=p.kv_group_token_bytes(tp, p.layers);
            for(const auto& id:call.request_ids){
                if(!sources.count(id) || !request_sources.count(id))throw std::runtime_error("TILELANG_JOINT_SOURCE_REQUEST_MISSING");
                const auto& source=sources.at(id);const auto begin=call.token_begin.at(id),end=call.token_end.at(id);
                if(end<=begin || (call.phase==Runtime::ModelCallPhase::Prefill?end>source.prompt_tokens:(begin==0 || end>source.decode_tokens)))throw std::runtime_error("TILELANG_JOINT_CALL_WINDOW_INVALID");
                const auto context=call.phase==Runtime::ModelCallPhase::Prefill?begin:source.prompt_tokens+begin-1;
                before[id]=context?((context*stride+kv.page_size_bytes-1)/kv.page_size_bytes)*kv.page_size_bytes:0;
            }
            // Reuse the formal lowering entry, including per-rank partition selection.
            auto expected=build_dense_execution(p,call,request_sources,before,kv.page_size_bytes);
            if(expected.size()!=items.size())throw std::runtime_error("TILELANG_JOINT_GRAPH_SIZE_MISMATCH");
            for(size_t i=0;i<items.size();++i){const auto& actual=items[i];auto want=expected[i];const auto& id=actual.fragment.fragment_id;
                DenseArchive::Archive a,b;a(want.fragment,want.buffer_outputs,want.expected_fragment_count_for_call,want.scheduling_dependency_fragment_ids);auto copy=actual;b(copy.fragment,copy.buffer_outputs,copy.expected_fragment_count_for_call,copy.scheduling_dependency_fragment_ids);
                if(a.bytes!=b.bytes || !all.emplace(id,&actual).second)throw std::runtime_error("TILELANG_JOINT_FRAGMENT_OR_BUFFER_MISMATCH");
                std::set<std::string> parents(actual.fragment.dependency_fragment_ids.begin(),actual.fragment.dependency_fragment_ids.end());
                parents.insert(actual.scheduling_dependency_fragment_ids.begin(),actual.scheduling_dependency_fragment_ids.end());
                if(i && actual.fragment.modeling_granularity!="tile" && !p.explicit_rank_execution)parents.insert(items[i-1].fragment.fragment_id);
                uint64_t unresolved=0;for(const auto& parent:parents){expected_successors[parent].push_back(id);unresolved+=!done.count(parent);}
                const auto dep=std::get<23>(v).find(id);if(dep==std::get<23>(v).end() || dep->second!=unresolved)throw std::runtime_error("TILELANG_JOINT_DEPENDENCY_STATE_MISMATCH");
                if (bool(actual.collective_operation) != bool(want.collective_operation))
                    throw std::runtime_error("TILELANG_JOINT_COLLECTIVE_MISSING");
                if (actual.collective_operation) {
                    auto wanted = *want.collective_operation;
                    wanted.ready_time_ps = submitted.count(id) ? submitted.at(id) : 0;
                    DenseArchive::Archive x, y; x(wanted); auto copy = *actual.collective_operation; y(copy);
                    if (x.bytes != y.bytes)
                        throw std::runtime_error("TILELANG_JOINT_COLLECTIVE_MISMATCH");
                }
                if(actual.device_task){
                    auto task=*actual.device_task;
                    if(!want.device_task)throw std::runtime_error("TILELANG_JOINT_DEVICE_TASK_MISSING");
                    auto wanted=*want.device_task;
                    wanted.ready_time_ps=submitted.count(id)?submitted.at(id):0;
                    DenseArchive::Archive x,y;x(wanted);y(task);
                    if(x.bytes!=y.bytes)throw std::runtime_error("TILELANG_JOINT_SOURCE_TASK_MISMATCH");
                    tasks.emplace(task.task_id,std::move(task));
                }
                if(granted.count(id))for(auto output:actual.buffer_outputs){
                    output.consumer_fragment_ids.erase(std::remove_if(output.consumer_fragment_ids.begin(),output.consumer_fragment_ids.end(),[&](const auto& c){return done.count(c);}),output.consumer_fragment_ids.end());
                    if(!output.consumer_fragment_ids.empty())live[id].push_back(std::move(output));
                }
            }
        }
        auto actual_successors=std::get<25>(v);
        for(auto it=actual_successors.begin();it!=actual_successors.end();)if(it->second.empty())it=actual_successors.erase(it);else{std::sort(it->second.begin(),it->second.end());++it;}
        for(auto& [id,children]:expected_successors){(void)id;std::sort(children.begin(),children.end());}
        if(actual_successors!=expected_successors)throw std::runtime_error("TILELANG_JOINT_SUCCESSOR_STATE_MISMATCH");
        if(ready_times!=std::get<29>(v))throw std::runtime_error("TILELANG_JOINT_BUFFER_READY_MISMATCH");
        for(const auto& [id,time]:granted){(void)time;if(!ready_times.count(id))throw std::runtime_error("TILELANG_JOINT_GRANT_WITHOUT_READY");}
        std::vector<BufferWait> waiting;for(const auto& entry:ready_order)if(!granted.count(entry.stage))waiting.push_back(entry);
        const auto& saved_waiting=std::get<28>(v);
        if(waiting.size()!=saved_waiting.size())throw std::runtime_error("TILELANG_JOINT_BUFFER_WAITER_MISMATCH");
        for(size_t i=0;i<waiting.size();++i)if(waiting[i].stage!=saved_waiting[i].stage || waiting[i].ready_event!=saved_waiting[i].ready_event || waiting[i].ready_time!=saved_waiting[i].ready_time)
            throw std::runtime_error("TILELANG_JOINT_BUFFER_WAITER_MISMATCH");
        // Audit allocation facts at the event that actually acquired the lease.
        // A pending buffer_grant has already reserved capacity in its parent transition.
        // Multiple live leases share a pool; max(single allocation) is not its peak.
        using BufferFact=std::tuple<std::string,std::string,uint64_t>;
        std::map<std::string,BufferFact> facts;
        for(const auto &record:checkpoint.committed_events)
            facts.emplace(record.event.event_id,BufferFact{record.event.event_kind,record.event.subject_id,record.event.event_time_ps});
        std::map<std::string,std::vector<std::string>> reservations;
        std::set<std::string> reserved;
        const auto grant_fact=[&](const auto &record) {
            const auto &e=record.event;if(e.event_kind!="buffer_grant")return;
            const auto &deps=e.dependency_event_ids;
            if(deps.empty() || deps.size()>2 || !facts.count(deps.front()) || !facts.count(deps.back()) ||
               std::get<0>(facts.at(deps.front()))!="stage_ready" ||
               std::get<1>(facts.at(deps.front()))!=e.subject_id ||
               std::get<2>(facts.at(deps.back()))!=e.event_time_ps ||
               (deps.size()==2 && std::get<0>(facts.at(deps.back()))!="stage_complete") ||
               !reserved.insert(e.subject_id).second)
                throw std::runtime_error("TILELANG_JOINT_BUFFER_RESERVATION_CAUSE_MISMATCH");
            reservations[deps.back()].push_back(e.subject_id);
        };
        for(const auto &record:checkpoint.committed_events)grant_fact(record);
        for(const auto &record:checkpoint.pending_events)grant_fact(record);
        Execution::FragmentBufferState audited(buffer_capacities);
        for(const auto &record:checkpoint.committed_events) {
            if(record.event.event_kind=="stage_complete")audited.complete_consumer(record.event.subject_id);
            const auto at=reservations.find(record.event.event_id);
            if(at!=reservations.end())for(const auto &producer:at->second) {
                if(!all.count(producer) || !audited.acquire(producer,all.at(producer)->buffer_outputs))
                    throw std::runtime_error("TILELANG_JOINT_BUFFER_RESERVATION_MISMATCH");
            }
        }
        for(const auto &[pool,capacity]:buffer_capacities) {
            (void)capacity;peaks[pool]=audited.peak(pool);
        }
        std::get<27>(v).validate_snapshot(buffer_capacities,live,peaks);
        const auto& operations=std::get<2>(v).resource_semantic_report.operations;
        std::map<std::string,const ResourceOperationRecord*> device_operations;
        for(const auto& op:operations)if(op.contract.resource_kind=="device"){
            if(!device_operations.emplace(op.contract.fragment_id,&op).second || !submitted.count(op.contract.fragment_id))throw std::runtime_error("TILELANG_JOINT_DEVICE_SUBMISSION_MISMATCH");
            const auto f=all.find(op.contract.fragment_id);if(f==all.end() || !f->second->device_task)throw std::runtime_error("TILELANG_JOINT_DEVICE_FRAGMENT_MISSING");
            const auto& task=*f->second->device_task;
            if(!task.source_program_sha256.empty()){
                if(op.attributes.at("source_program_sha256")!=task.source_program_sha256 || op.attributes.at("source_selection_id")!=task.source_selection_id ||
                   op.attributes.at("source_operation_id")!=task.source_operation_id || op.completion_time_ps-op.start_time_ps!=task.declared_service_ps)
                    throw std::runtime_error("TILELANG_JOINT_SOURCE_IDENTITY_MISMATCH");
                if(!task.source_cost_schema.empty()) {
                    const auto matches=[&](const char *key,const std::string &value) {
                        const auto found=op.attributes.find(key);return found!=op.attributes.end() && found->second==value;
                    };
                    if(!matches("source_cost_schema",task.source_cost_schema) ||
                       !matches("source_cost_point_id",task.source_cost_point_id) ||
                       !matches("source_cost_profile_id",task.source_cost_profile_id) ||
                       !matches("calibration_asset_sha256",task.source_cost_asset_sha256))
                        throw std::runtime_error("TILELANG_JOINT_SOURCE_COORDINATE_MISMATCH");
                }
            }
            if(!done.count(op.contract.fragment_id)){
                const auto pending=pending_completion.find(op.contract.fragment_id);
                if(pending==pending_completion.end() || pending->second.size()!=1 || pending->second.front()->event.event_time_ps!=op.completion_time_ps)
                    throw std::runtime_error("TILELANG_JOINT_PENDING_COMPLETION_MISSING");
            } else if(completed_times.at(op.contract.fragment_id)!=op.completion_time_ps)throw std::runtime_error("TILELANG_JOINT_COMPLETION_TIME_MISMATCH");
        }
        for(const auto& [id,time]:submitted){(void)time;const auto f=all.find(id);if(f==all.end())throw std::runtime_error("TILELANG_JOINT_SUBMITTED_FRAGMENT_MISSING");
            if(f->second->device_task && !device_operations.count(id))throw std::runtime_error("TILELANG_JOINT_DEVICE_SUBMISSION_MISSING");}
        std::get<0>(v).validate_device_snapshot(operations,tasks);
    }
}

std::shared_ptr<const DenseRuntimeSnapshot> load_snapshot(
    const std::string &path, const std::string &joint_sha, const Plan &plan,
    const std::map<std::string, uint64_t> &buffer_capacities,
    const std::function<SavedOwners()> &capture_owners) {
    const auto &input = plan.input;
    DenseArchive::Archive archive(read_dense_file(path));
    std::string layout;archive(layout);if(layout!=TILESIM_DENSE_ARCHIVE_LAYOUT)throw std::runtime_error("DENSE_SNAPSHOT_LAYOUT_VERSION_MISMATCH");
    std::string identity;DesCheckpoint checkpoint;archive(identity,checkpoint);
    if(identity!=joint_sha)throw std::runtime_error("DENSE_JOINT_SNAPSHOT_IDENTITY_MISMATCH");
    auto owners=capture_owners();archive_owners(archive,owners,plan.p.parallel_plan.enabled());
    std::map<std::string,std::shared_ptr<const Fabric::FlowDesFabricModule>> frozen;
    uint64_t count=0;archive(count);
    if(count>input.topology.domains.size())throw std::runtime_error("DENSE_SNAPSHOT_FABRIC_COUNT_INVALID");
    for(uint64_t i=0;i<count;++i){
        std::string id;archive(id);
        const auto domain=std::find_if(input.topology.domains.begin(),input.topology.domains.end(),[&](const auto &d){return d.domain_id==id;});
        if(domain==input.topology.domains.end())throw std::runtime_error("DENSE_SNAPSHOT_FABRIC_ID_INVALID");
        const auto binding=std::find_if(input.topology.module_bindings.begin(),input.topology.module_bindings.end(),[&](const auto &v){return v.module_name==domain->module_binding;});
        if(binding==input.topology.module_bindings.end() || (binding->module_name!="flow_scale_up_des" && binding->module_name!="flow_scale_out_des"))throw std::runtime_error("DENSE_SNAPSHOT_FABRIC_TYPE_INVALID");
        auto copy=std::make_unique<Fabric::FlowDesFabricModule>(binding->module_name,binding->module_kind);
        copy->load_domain_spec(*domain,*binding,input.topology);archive(*copy);
        if(!frozen.emplace(id,std::shared_ptr<const Fabric::FlowDesFabricModule>(std::move(copy))).second)
            throw std::runtime_error("DENSE_SNAPSHOT_FABRIC_DUPLICATE");
    }
    archive.finish();
    validate_owners(owners,checkpoint,plan,buffer_capacities);
    return std::make_shared<const DenseRuntimeSnapshot>(std::move(owners),std::move(checkpoint),identity,std::move(frozen));
}

DenseRuntimeSnapshot::Encoder snapshot_encoder(bool parallel_owners) {
    return [parallel_owners](const DenseRuntimeSnapshot &saved) {
        auto state=std::any_cast<const SavedOwners&>(saved.owners);
        DenseArchive::Archive archive;
        std::string layout=TILESIM_DENSE_ARCHIVE_LAYOUT;archive(layout);
        auto identity=saved.identity_sha256;auto checkpoint=saved.checkpoint;archive(identity,checkpoint);
        archive_owners(archive,state,parallel_owners);
        uint64_t module_count=saved.fabric.size();archive(module_count);
        for(const auto &[id,module]:saved.fabric){auto key=id;auto copy=module->clone_boundary_state();archive(key,*copy);}
        return archive.bytes;
    };
}

} // namespace DenseRuntime
} // namespace TileSim::Core
