#pragma once
#include "SueStageTiming.h"
namespace TileSim::Fabric {
// Exclusive residence categories and overlapping state predicates are distinct.
struct SueVcGates {
    struct State {uint64_t at=0,head=0,mask=0,bytes=0;};
    using Key=std::tuple<std::string,std::string,uint64_t>;
    std::ifstream file;
    std::map<Key,std::vector<State>> history;
    uint64_t rows=0,last_at=0;
    static void require(bool b,const char* e){SueStageTiming::require(b,e);}
    void open(const std::string& directory){file.open(directory+"/native-vc-gates.csv");std::string line;std::getline(file,line);require(line=="time_ps,device_mac,peer_mac,vc,head_seq,mask,packet_bytes","SUE_GATE_HEADER_INVALID");}
    void read(uint64_t frontier){file.clear();std::string line;while(std::getline(file,line)){
        require(++rows<=1000000,"SUE_GATE_ROW_BUDGET");std::replace(line.begin(),line.end(),',',' ');std::istringstream in(line);uint64_t at=0,vc=0,head=0,mask=0,bytes=0;std::string mac,peer,extra;
        require(bool(in>>at>>mac>>peer>>vc>>head>>mask>>bytes)&&!(in>>extra)&&vc<2&&mask<64&&at>=last_at&&at<=frontier,"SUE_GATE_ROW_INVALID");last_at=at;
        auto& list=history[{mac,peer,vc}];if(!list.empty()&&list.back().at==at)list.back()={at,head,mask,bytes};else list.push_back({at,head,mask,bytes});
    }}
    SueStageTiming::Result compose(uint64_t flow,uint64_t transaction,const std::vector<uint64_t>& route,const SueStageTiming& stage){
        std::map<std::string,uint64_t> total;std::map<uint64_t,uint64_t> overlaps;uint64_t residence=0;std::ostringstream hops;hops<<'[';
        const std::map<uint64_t,std::string> single={{1,"port_busy"},{2,"llr_recovery"},{4,"llr_window"},{8,"link_credit"},{16,"priority_queue"}};
        for(size_t i=0;i+1<route.size();++i){
            auto edge=stage.edges.at({route[i],route[i+1]});const auto& span=stage.spans.at({flow,transaction,edge.first});const auto key=Key{edge.first,edge.second,span.vc};const auto found=history.find(key);require(found!=history.end(),"SUE_GATE_HISTORY_MISSING");const auto& states=found->second;
            uint64_t cursor=span.enter;std::map<std::string,uint64_t> sums;size_t pos=0;while(pos+1<states.size()&&states[pos+1].at<=cursor)++pos;
            while(cursor<span.exit){
                const bool covered=states[pos].at<=cursor;const uint64_t end=!covered?std::min(span.exit,states[pos].at):(pos+1<states.size()?std::min(span.exit,states[pos+1].at):span.exit);require(end>=cursor,"SUE_GATE_TIME_REVERSED");const auto dt=end-cursor;const auto& s=states[pos];std::string reason;
                if(!covered||s.mask&32||s.bytes==0||s.head>span.seq)reason="unobserved";
                else if(s.head!=span.seq)reason="fifo_predecessor";
                else if(s.mask==0)reason="eligible_unserved";
                else if(single.count(s.mask))reason=single.at(s.mask);
                else reason="multiple_blockers";
                sums[reason]+=dt;if(covered&&s.bytes&&s.head==span.seq)overlaps[s.mask]+=dt;
                cursor=end;if(pos+1<states.size()&&states[pos+1].at<=cursor)++pos;
            }
            uint64_t sum=0;for(const auto& [name,value]:sums){sum+=value;total[name]+=value;}require(sum==span.exit-span.enter,"SUE_GATE_HOP_NOT_ADDITIVE");residence+=sum;
            if(i){hops<<',';}hops<<"{\"sender\":"<<SueStageTiming::quoted(edge.first)<<",\"peer\":"<<SueStageTiming::quoted(edge.second)<<",\"vc\":"<<span.vc<<",\"seq\":"<<span.seq<<",\"residence_ps\":"<<sum<<",\"exclusive_ps\":{";bool comma=false;
            for(const auto& [name,value]:sums){if(comma)hops<<',';comma=true;hops<<SueStageTiming::quoted(name)<<':'<<value;}hops<<"}}";
        }hops<<']';SueStageTiming::Result result;std::ostringstream out;out<<"{\"native_flow_id\":"<<flow<<",\"transaction\":"<<transaction<<",\"scope\":\"actual_state_predicates_during_last_delivery_vc_residence_not_counterfactual_cause\",\"residence_ps\":"<<residence<<",\"hops\":"<<hops.str()<<",\"head_gate_mask_ps\":{";bool comma=false;
        for(const auto& [mask,value]:overlaps){if(comma)out<<',';comma=true;out<<'"'<<mask<<"\":"<<value;}out<<"},\"exclusive_ps\":{";comma=false;uint64_t sum=0;
        for(const auto& [name,value]:total){if(comma)out<<',';comma=true;out<<SueStageTiming::quoted(name)<<':'<<value;sum+=value;result.values["native_vc_gate_"+name+"_ps"]=double(value);}out<<"}}";require(sum==residence,"SUE_GATE_TOTAL_NOT_ADDITIVE");result.values["native_vc_gate_residence_ps"]=double(residence);result.evidence=out.str();return result;
    }
};
} // namespace TileSim::Fabric
