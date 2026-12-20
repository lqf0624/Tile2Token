#pragma once
#include "SueVcGates.h"
namespace TileSim::Fabric {
// These links explain already counted residence. They never schedule a frame.
struct SueWaitLinks {
    struct Occupancy {std::string sender,peer;uint64_t uid=0,protocol=0,vc=0,seq=0,begin=0,end=0,attempt=0;std::vector<std::pair<uint64_t,uint64_t>> owners;};
    std::ifstream file;std::vector<Occupancy> occupancy;std::map<std::string,size_t> active;
    std::map<std::tuple<std::string,std::string,uint64_t,uint64_t,uint64_t,uint64_t>,uint64_t> attempts;
    uint64_t rows=0,last_at=0,frontier=0;
    static void require(bool v,const char* e){SueStageTiming::require(v,e);}
    void open(const std::string& directory){file.open(directory+"/native-port-occupancy.csv");std::string line;std::getline(file,line);require(line=="time_ps,event,device_mac,peer_mac,packet_uid,protocol,vc,seq,transactions","SUE_WAIT_LINK_HEADER_INVALID");}
    void read(uint64_t now){frontier=now;file.clear();std::string line;while(std::getline(file,line)){
        require(++rows<=1000000,"SUE_WAIT_LINK_ROW_BUDGET");std::replace(line.begin(),line.end(),',',' ');std::istringstream in(line);std::string event,owners,extra;Occupancy frame;uint64_t at=0;
        require(bool(in>>at>>event>>frame.sender>>frame.peer>>frame.uid>>frame.protocol>>frame.vc>>frame.seq>>owners)&&!(in>>extra)&&at>=last_at&&at<=now,"SUE_WAIT_LINK_ROW_INVALID");last_at=at;
        if(owners!="-"){std::replace(owners.begin(),owners.end(),';',' ');std::istringstream list(owners);std::string item;while(list>>item){std::replace(item.begin(),item.end(),':',' ');std::istringstream fields(item);uint64_t flow=0,transaction=0;require(bool(fields>>flow>>transaction)&&!(fields>>extra),"SUE_WAIT_LINK_OWNER_INVALID");frame.owners.emplace_back(flow,transaction);}}
        if(event=="begin"){
            require(!active.count(frame.sender),"SUE_WAIT_LINK_PORT_OVERLAP");frame.begin=at;frame.attempt=++attempts[{frame.sender,frame.peer,frame.uid,frame.protocol,frame.vc,frame.seq}];active[frame.sender]=occupancy.size();occupancy.push_back(std::move(frame));
        }else if(event=="end"){
            require(active.count(frame.sender),"SUE_WAIT_LINK_END_WITHOUT_BEGIN");auto& pending=occupancy.at(active.at(frame.sender));require(pending.uid==frame.uid&&pending.peer==frame.peer&&pending.protocol==frame.protocol&&pending.vc==frame.vc&&pending.seq==frame.seq&&pending.owners==frame.owners&&at>=pending.begin,"SUE_WAIT_LINK_END_IDENTITY_INVALID");pending.end=at;active.erase(frame.sender);
        }else throw std::runtime_error("SUE_WAIT_LINK_EVENT_UNKNOWN");
    }}
    static void frame_json(std::ostringstream& out,const Occupancy& p){out<<"{\"sender\":"<<SueStageTiming::quoted(p.sender)<<",\"peer\":"<<SueStageTiming::quoted(p.peer)<<",\"packet_uid\":"<<p.uid<<",\"protocol\":"<<p.protocol<<",\"vc\":"<<p.vc<<",\"seq\":"<<p.seq<<",\"attempt\":"<<p.attempt<<",\"begin_ps\":"<<p.begin<<",\"end_ps\":"<<p.end<<",\"owners\":[";bool comma=false;for(const auto& [flow,transaction]:p.owners){if(comma)out<<',';comma=true;out<<"{\"flow_id\":"<<flow<<",\"transaction\":"<<transaction<<'}';}out<<"]}";}
    struct Partition {uint64_t begin=0,end=0,mask=32;std::string category;};
    static std::vector<Partition> partition(const SueStageTiming::Span& tx,const std::vector<SueVcGates::State>* states){
        std::vector<Partition> out;uint64_t cursor=tx.enter;
        const auto push=[&](uint64_t begin,uint64_t end,uint64_t mask,const std::string& reason){if(end<=begin)return;require(begin==cursor,"SUE_WAIT_LINK_PARTITION_GAP_OR_OVERLAP");out.push_back({begin,end,mask,reason});cursor=end;};
        if(!states||states->empty())push(tx.enter,tx.exit,32,"unobserved");
        else{
            if(states->front().at>tx.enter)push(tx.enter,std::min(tx.exit,states->front().at),32,"unobserved_prefix");
            for(size_t i=0;i<states->size();++i){const auto& state=states->at(i);const auto begin=std::max(tx.enter,state.at),end=std::min(tx.exit,i+1<states->size()?states->at(i+1).at:tx.exit);if(end<=begin)continue;
                const auto category=!state.bytes||state.mask&32||state.head>tx.seq?"unobserved":state.head<tx.seq?"fifo_predecessor":state.mask==0?"eligible_unserved":(state.mask&(state.mask-1))?"multiple_blockers":"single_blocker";
                push(begin,end,state.mask,category);
            }
        }
        require(cursor==tx.exit,"SUE_WAIT_LINK_PARTITION_INCOMPLETE");return out;
    }
    std::string compose(uint64_t flow,uint64_t transaction,const std::string& phase,const std::vector<uint64_t>& route,const SueStageTiming& stage,const SueVcGates& gates){
        using Frame=SueStageTiming::Frame;
        std::map<Frame,const SueStageTiming::Span*> sent;
        std::map<std::string,uint64_t> node_by_mac;
        for(const auto& [nodes,edge]:stage.edges){node_by_mac[edge.first]=nodes.first;node_by_mac[edge.second]=nodes.second;}
        for(const auto& [identity,span]:stage.spans)if(span.sending&&span.tx)sent[{std::get<2>(identity),span.peer,span.vc,span.seq}]=&span;
        std::vector<Frame> work;std::map<Frame,size_t> ids;std::vector<size_t> roots;
        const auto add=[&](const Frame& key){const auto found=ids.find(key);if(found!=ids.end())return found->second;require(sent.count(key),"SUE_WAIT_LINK_FRAME_NOT_SENT");require(work.size()<256,"SUE_WAIT_LINK_GRAPH_BUDGET");const auto id=work.size();ids[key]=id;work.push_back(key);return id;};
        for(size_t i=0;i+1<route.size();++i){const auto edge=stage.edges.at({route[i],route[i+1]});const auto& tx=stage.spans.at({flow,transaction,edge.first});roots.push_back(add({edge.first,edge.second,tx.vc,tx.seq}));}
        std::ostringstream nodes,edges;nodes<<'[';edges<<'[';bool edge_comma=false;uint64_t missing_identity=0,unresolved_gates=0;std::set<size_t> attempts_used;
        const auto edge=[&](size_t target,size_t prerequisite,const char* kind,uint64_t begin,uint64_t end,uint64_t mask,int64_t physical){
            require(sent.at(work[prerequisite])->exit<sent.at(work[target])->exit,"SUE_WAIT_LINK_NONCAUSAL_EDGE");
            if(edge_comma){edges<<',';}edge_comma=true;edges<<"{\"target\":"<<target<<",\"prerequisite\":"<<prerequisite<<",\"kind\":"<<SueStageTiming::quoted(kind)<<",\"begin_ps\":"<<begin<<",\"end_ps\":"<<end<<",\"gate_mask\":"<<mask<<",\"physical_attempt_id\":"<<physical<<",\"add_to_elapsed\":false}";
        };
        for(size_t id=0;id<work.size();++id){
            const auto key=work[id];const auto& [sender,peer,vc,seq]=key;const auto& tx=*sent.at(key);if(id){nodes<<',';}
            nodes<<"{\"id\":"<<id<<",\"sender\":"<<SueStageTiming::quoted(sender)<<",\"peer\":"<<SueStageTiming::quoted(peer)<<",\"vc\":"<<vc<<",\"seq\":"<<seq<<",\"vc_enter_ps\":"<<tx.enter<<",\"first_tx_ps\":"<<tx.exit<<",\"owners\":[";bool comma=false;
            std::set<Frame> upstream;
            for(const auto& [owned,transactions]:stage.members)if(owned.second==key)for(auto t:transactions){
                if(comma){nodes<<',';}comma=true;nodes<<"{\"flow_id\":"<<owned.first<<",\"transaction\":"<<t<<'}';
                // Actual same-payload identity through this physical node, already
                // checked against the exact native route by the base contract.
                for(const auto& [identity,rx]:stage.spans)if(std::get<0>(identity)==owned.first&&std::get<1>(identity)==t&&!rx.sending&&rx.exited&&node_by_mac.at(std::get<2>(identity))==node_by_mac.at(sender)){
                    require(rx.exit<=tx.enter,"SUE_WAIT_LINK_FORWARD_ORDER_INVALID");upstream.insert({rx.peer,std::get<2>(identity),rx.vc,rx.seq});
                }
            }
            nodes<<"],\"physical_attempt_ids\":[";comma=false;
            for(size_t p=0;p<occupancy.size();++p){const auto& busy=occupancy[p];if(!busy.owners.empty()&&Frame{busy.sender,busy.peer,busy.vc,busy.seq}==key){if(comma){nodes<<',';}comma=true;nodes<<p;attempts_used.insert(p);}}
            nodes<<"],\"residence_partition\":[";const auto state_history=gates.history.find({sender,peer,vc});const auto parts=partition(tx,state_history==gates.history.end()?nullptr:&state_history->second);bool partition_comma=false;
            for(const auto& part:parts){if(partition_comma){nodes<<',';}partition_comma=true;nodes<<"{\"begin_ps\":"<<part.begin<<",\"end_ps\":"<<part.end<<",\"mask\":"<<part.mask<<",\"category\":"<<SueStageTiming::quoted(part.category)<<'}';}
            nodes<<"],\"unresolved_gates\":[";bool unknown_comma=false;
            const auto unknown=[&](uint64_t begin,uint64_t end,uint64_t mask,const char* reason,int64_t physical=-1){if(unknown_comma){nodes<<',';}unknown_comma=true;++unresolved_gates;nodes<<"{\"begin_ps\":"<<begin<<",\"end_ps\":"<<end<<",\"mask\":"<<mask<<",\"reason\":"<<SueStageTiming::quoted(reason)<<",\"physical_attempt_id\":"<<physical<<'}';};
            for(const auto& before:upstream){if(sent.count(before))edge(id,add(before),"same_transaction_forwarding",tx.enter,tx.enter,0,-1);else{++missing_identity;unknown(tx.enter,tx.enter,32,"upstream_frame_identity_missing");}}
            const auto history=gates.history.find({sender,peer,vc});
            if(history==gates.history.end())unknown(tx.enter,tx.exit,32,"gate_history_missing");
            else{
                const auto& states=history->second;if(states.empty())unknown(tx.enter,tx.exit,32,"gate_history_empty");if(!states.empty()&&states.front().at>tx.enter)unknown(tx.enter,std::min(tx.exit,states.front().at),32,"gate_prefix_unobserved");
                for(size_t j=0;j<states.size();++j){const auto& state=states[j];const auto begin=std::max(tx.enter,state.at);const auto end=std::min(tx.exit,j+1<states.size()?states[j+1].at:tx.exit);if(end<=begin)continue;
                    if(!state.bytes||state.mask&32||state.head>seq){unknown(begin,end,state.mask,"head_state_unobserved");continue;}
                    if(state.head<seq){const Frame head{sender,peer,vc,state.head};if(sent.count(head))edge(id,add(head),"actual_fifo_head",begin,end,state.mask,-1);else{++missing_identity;unknown(begin,end,state.mask,"fifo_head_identity_missing");}continue;}
                    if(state.mask&1){uint64_t covered=0;for(size_t p=0;p<occupancy.size();++p){const auto& busy=occupancy[p];if(busy.sender!=sender)continue;const auto a=std::max(begin,busy.begin),b=std::min(end,busy.end?busy.end:frontier);if(b<=a)continue;covered+=b-a;attempts_used.insert(p);
                        if(busy.owners.empty()){unknown(a,b,state.mask,"actual_control_port_occupancy_no_data_predecessor",static_cast<int64_t>(p));continue;}
                        const Frame prior{busy.sender,busy.peer,busy.vc,busy.seq};if(sent.count(prior))edge(id,add(prior),busy.vc!=vc?"cross_vc_port_occupancy":"same_vc_port_occupancy",a,b,state.mask,static_cast<int64_t>(p));else{++missing_identity;unknown(a,b,state.mask,"port_owner_identity_missing");}
                    }if(covered!=end-begin){++missing_identity;unknown(begin,end,state.mask,"physical_occupancy_coverage_missing");}}
                    if(state.mask&~uint64_t(1))unknown(begin,end,state.mask&~uint64_t(1),"predicate_observed_owner_or_unique_cause_unresolved");
                    if(state.mask==0)unknown(begin,end,0,"eligible_unserved_scheduler_residual");
                }
            }
            nodes<<"]}";
        }nodes<<']';edges<<']';std::ostringstream out;out<<"{\"phase_id\":"<<SueStageTiming::quoted(phase)<<",\"flow_id\":"<<flow<<",\"transaction\":"<<transaction<<",\"scope\":\"non_additive_actual_constraint_ancestors_not_counterfactual_delay\",\"root_frame_ids\":[";
        for(size_t i=0;i<roots.size();++i){if(i)out<<',';out<<roots[i];}out<<"],\"nodes\":"<<nodes.str()<<",\"edges\":"<<edges.str()<<",\"physical_attempts\":[";bool comma=false;
        for(auto id:attempts_used){if(comma){out<<',';}comma=true;out<<"{\"id\":"<<id<<",\"frame\":";frame_json(out,occupancy[id]);out<<'}';}
        out<<"],\"missing_identity_count\":"<<missing_identity<<",\"unresolved_gate_interval_count\":"<<unresolved_gates<<",\"add_to_elapsed\":false}";return out.str();
    }
};
} // namespace TileSim::Fabric
