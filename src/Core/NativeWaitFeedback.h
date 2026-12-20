#pragma once
#include "Core/LayerAdapters.h"
#include "Core/JsonValue.h"
#include "Core/TextSupport.h"
#include <algorithm>
#include <map>
#include <set>
#include <sstream>
namespace TileSim::Core {
// Joins declared dependency identities with committed events. No new timing model.
inline void annotate_native_wait_feedback(S7ResourceSemanticReport& report){
    if(std::none_of(report.fabric_timeline.begin(),report.fabric_timeline.end(),[](const auto& flow){return flow.resource_annotations.count("native_wait_link_observed")!=0;}))return;
    // Async completions need the submission's declared dependencies. Completion
    // fields win; fill only missing attributes from the operation history.
    std::map<std::string,ResourceOperationRecord> merged;
    for(const auto& op:report.operations){
        auto copy=op;const auto prior=merged.find(op.contract.operation_id);
        if(prior!=merged.end()){
            for(const auto& attribute:prior->second.attributes)copy.attributes.emplace(attribute);
            if(copy.dependency_operation_ids.empty())copy.dependency_operation_ids=prior->second.dependency_operation_ids;
        }
        merged[op.contract.operation_id]=std::move(copy);
    }
    std::map<std::string,std::vector<const ResourceOperationRecord*>> fragments;
    std::map<std::string,const ResourceOperationRecord*> operations;
    std::map<std::string,const SimulationEventContract*> events,submitted,completed;
    for(const auto& [id,op]:merged)if(op.state=="completed"){fragments[op.contract.fragment_id].push_back(&op);operations[id]=&op;}
    for(const auto& record:report.des_committed_events){const auto& event=record.event;events[event.event_id]=&event;if(event.event_kind=="stage_submit")submitted[event.subject_id]=&event;if(event.event_kind=="stage_complete")completed[event.subject_id]=&event;}
    // A buffered submit is caused by a grant. Only its stage_ready ancestry is
    // the declared predecessor; the grant's other parent frees buffer capacity.
    const auto selected_predecessor=[&](const SimulationEventContract* event){
        std::set<std::string> seen;
        while(event && seen.insert(event->event_id).second){
            if(event->event_kind=="stage_complete")return event;
            if(event->event_kind!="stage_submit" && event->event_kind!="stage_ready" && event->event_kind!="buffer_grant")break;
            if(event->dependency_event_ids.empty() || (event->event_kind!="buffer_grant" && event->dependency_event_ids.size()!=1))break;
            const auto parent=events.find(event->dependency_event_ids.front());
            if(parent==events.end())break;
            if(event->event_kind=="buffer_grant" && (parent->second->event_kind!="stage_ready" || parent->second->subject_id!=event->subject_id))break;
            event=parent->second;
        }
        return static_cast<const SimulationEventContract*>(nullptr);
    };
    const auto quote=[](const std::string& s){return "\""+escape_json_string(s)+"\"";};
    for(auto& flow:report.fabric_timeline){
        if(!flow.resource_annotations.count("native_wait_link_observed"))continue;
        std::ostringstream out;out<<"{\"phase_id\":"<<quote(flow.phase_id)<<",\"collective_operation_id\":"<<quote(flow.collective_id)<<",\"completion_boundary\":\"actual_payload_and_required_native_confirmations\",\"successors\":[";bool comma=false;
        const auto source=operations.find(flow.collective_id);
        if(source==operations.end()){flow.resource_annotations["native_wait_link_feedback"]="{\"status\":\"unresolved_collective_identity\"}";continue;}
        for(const auto& [successor_id,successor]:merged){
            if(successor.state!="completed"){continue;}std::set<std::string> deps;bool unresolved=false;
            for(const auto& id:successor.dependency_operation_ids){const auto op=operations.find(id);if(op==operations.end())unresolved=true;else deps.insert(op->second->contract.fragment_id);}
            const auto declaration=successor.attributes.find("dependency_fragment_ids");
            if(declaration!=successor.attributes.end()){
                const auto value=JsonParser(declaration->second).parse();if(!value.is_array())unresolved=true;else for(const auto& entry:value.as_array()){if(!entry.is_string())unresolved=true;else deps.insert(entry.as_string());}
            }
            if(!deps.count(source->second->contract.fragment_id))continue;
            uint64_t latest=0;std::vector<std::string> tied;
            for(const auto& dep:deps){
                uint64_t at=0;const auto committed=completed.find(dep);
                if(committed!=completed.end())at=committed->second->event_time_ps;
                else {const auto f=fragments.find(dep);if(f==fragments.end()){unresolved=true;continue;}
                    for(const auto* operation:f->second)at=std::max(at,operation->completion_time_ps);}
                if(at>latest){latest=at;tied.clear();}if(at==latest)tied.push_back(dep);}
            std::string selected="unresolved";const auto start=submitted.find(successor.contract.fragment_id);std::string parent_id;
            if(start!=submitted.end())if(const auto* parent=selected_predecessor(start->second)){
                parent_id=parent->event_id;
                if(deps.count(parent->subject_id))selected=parent->subject_id==source->second->contract.fragment_id?"selected_committed_predecessor":"other_committed_predecessor";
            }
            if(comma){out<<',';}comma=true;out<<"{\"fragment_id\":"<<quote(successor.contract.fragment_id)<<",\"operation_id\":"<<quote(successor.contract.operation_id)<<",\"declaration_source\":\"union_of_operation_and_fragment_dependencies\",\"status\":"<<quote(unresolved?"unresolved_declared_dependencies":"resolved")<<",\"source_completion_ps\":"<<source->second->completion_time_ps<<",\"latest_declared_dependency_ps\":"<<(unresolved?"null":std::to_string(latest))<<",\"successor_start_ps\":"<<successor.start_time_ps<<",\"selected_parent_event_id\":"<<quote(parent_id)<<",\"committed_selection\":"<<quote(selected)<<",\"latest_dependency_ties\":[";
            for(size_t i=0;i<tied.size();++i){if(i)out<<',';out<<quote(tied[i]);}out<<"],\"source_latest_state\":"<<quote(unresolved?"unresolved":source->second->completion_time_ps==latest?(tied.size()>1?"tied_latest":"unique_latest"):"earlier_with_slack")<<",\"slack_to_latest_ps\":"<<(unresolved?"null":std::to_string(latest>=source->second->completion_time_ps?latest-source->second->completion_time_ps:0))<<",\"successor_ready_to_start_residual_ps\":"<<(unresolved||successor.start_time_ps<latest?"null":std::to_string(successor.start_time_ps-latest))<<",\"add_to_elapsed\":false}";
        }out<<"],\"source_fragment_id\":"<<quote(source->second->contract.fragment_id)<<",\"flow_reliable_completion_ps\":"<<flow.finish_time_ps<<",\"collective_completion_ps\":"<<source->second->completion_time_ps<<",\"add_to_elapsed\":false}";flow.resource_annotations["native_wait_link_feedback"]=out.str();
    }
}
} // namespace TileSim::Core
