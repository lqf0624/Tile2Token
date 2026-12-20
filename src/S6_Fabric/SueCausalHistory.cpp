#include "S6_Fabric/SueFabricModule.h"
#include "Core/CalibrationProfileJson.h"
#include "Core/TextSupport.h"
#include "Core/Sha256.h"
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <set>
#include <sstream>
#include <stdexcept>
#include <unistd.h>

namespace TileSim::Fabric {
namespace {
// Budgets refer to different representations. JSON escaping can expand one
// decoded byte to six encoded bytes, and the checkpoint nests JSON once more.
constexpr size_t history_component_budget = 4ULL * 1024 * 1024;
constexpr size_t history_payload_budget = 16ULL * 1024 * 1024;
constexpr size_t history_checkpoint_budget = 6 * history_payload_budget + 256;
std::string q(const std::string &s) { return "\"" + Core::escape_json_string(s) + "\""; }
std::string file(const std::string &p) {
    if (std::filesystem::file_size(p) > history_component_budget) throw std::runtime_error("SUE_HISTORY_FILE_TOO_LARGE");
    std::ifstream f(p); std::ostringstream s; s << f.rdbuf();
    if (!f) throw std::runtime_error("SUE_HISTORY_FILE_UNREADABLE");
    return s.str();
}
uint64_t number(const Core::JsonObject &o, const std::string &key) {
    const auto &s = o.at(key).as_string();
    if (s.empty() || s.find_first_not_of("0123456789") != std::string::npos)
        throw std::runtime_error("SUE_HISTORY_TIME_INVALID");
    size_t end = 0; auto n = std::stoull(s, &end);
    if (end != s.size()) throw std::runtime_error("SUE_HISTORY_TIME_INVALID");
    return n;
}
std::string prefix(const std::string &csv, uint64_t before) {
    std::istringstream s(csv); std::string line, result;
    if (!std::getline(s, line) || line != "time_ps,queued_bytes,tx_credits,credits_to_return,wire_inflight_data_frames")
        throw std::runtime_error("SUE_HISTORY_STATE_SCHEMA_INVALID");
    result = line + '\n';
    while (std::getline(s, line)) {
        auto comma = line.find(',');
        if (comma == std::string::npos) throw std::runtime_error("SUE_HISTORY_STATE_INVALID");
        if (std::stoull(line.substr(0, comma)) >= before) break;
        result += line + '\n';
    }
    return result;
}
std::map<std::string, Core::JsonValue> flows(const std::string &text) {
    std::map<std::string, Core::JsonValue> out;
    const auto doc = Core::JsonParser(text).parse();
    for (const auto &v : doc.as_object().at("flows").as_array())
        if (!out.emplace(Core::get_string(v.as_object(), "phase_id"), v).second)
            throw std::runtime_error("SUE_HISTORY_DUPLICATE_RESULT");
    return out;
}
}
std::string SueFabricModule::causal_config_sha() const {
    std::ostringstream s;
    s << domain_.domain_id << ':' << binding_.module_name << ':' << binding_.module_version << ':'
      << binding_.config_profile << '\n';
    for (const auto &e : endpoints_) s << q(e) << '\n';
    for (const auto &[k,v] : binding_.override_params) s << q(k) << ':' << q(v) << '\n';
    for (const auto &l : topology_.links) if (l.domain_id == domain_.domain_id)
        s << q(l.src_device) << q(l.dst_device) << std::setprecision(17) << l.bandwidth_gbps << ':' << l.latency_us << '\n';
    // The backend manifest binds driver + original binary + linked protocol libraries.
    s << file(parameter("backend_executable") + ".tilesim.json") << file(parameter("adapter_script"));
    return Core::sha256_content(s.str());
}
TransferResult SueFabricModule::execute_causal_transfer(const TransferRequest &r, const ExecutionContext &c) {
    TransferResult failed; failed.start_time_ps = failed.finish_time_ps = c.logical_time_ps;
    auto reject = [&](const std::string &why) { failed.fallback_reason = why; return failed; };
    const auto invalid = preflight_transfer(r); if (!invalid.empty()) return reject(invalid);
    if (r.phase_id.empty()) return reject("SUE_HISTORY_PHASE_REQUIRED");
    if (causal_flows_.size() >= 16) return reject("SUE_HISTORY_FLOW_BUDGET");
    if (!causal_flows_.empty() && c.logical_time_ps < last_finish_)
        return reject("SUE_DYNAMIC_OVERLAP_REQUIRES_ONLINE_BACKEND");
    if (std::any_of(causal_flows_.begin(), causal_flows_.end(), [&](const auto &f) { return f.phase == r.phase_id; }))
        return reject("SUE_DUPLICATE_FLOW_CONSUMPTION");
    try {
        std::string why; if (!validate_domain_spec(why)) return reject(why);
        const auto config = causal_config_sha();
        // Bind configuration on the first successful history, not by accepting mutable paths.
        if (!causal_result_.empty()) {
            const auto saved = Core::JsonParser(causal_result_).parse();
            if (Core::get_string(saved.as_object(), "causal_config_sha256") != config)
                return reject("SUE_HISTORY_CONFIG_CHANGED");
        }
        const auto origin = causal_flows_.empty() ? c.logical_time_ps : causal_origin_;
        const auto offset = c.logical_time_ps - origin;
        if (offset > 100000000) return reject("SUE_HISTORY_TIME_BUDGET");
        const auto aligned = offset + (1000 - offset % 1000) % 1000;
        if (aligned > 100000000 || aligned > UINT64_MAX - origin)
            return reject("SUE_HISTORY_TIME_BUDGET");
        auto history = causal_flows_;
        history.push_back({r.phase_id,r.src_endpoints.front(),r.dst_endpoints.front(),r.message_bytes,c.logical_time_ps,origin+aligned});
        size_t total = 0; for (const auto &f : history) total += f.bytes;
        if (total > 4194304) return reject("SUE_HISTORY_BYTE_BUDGET");
        std::filesystem::create_directories(parameter("work_directory"));
        std::string pattern = parameter("work_directory") + "/history-XXXXXX";
        std::vector<char> path(pattern.begin(), pattern.end()); path.push_back('\0');
        const auto made = mkdtemp(path.data()); if (!made) throw std::runtime_error("SUE_HISTORY_DIRECTORY_FAILED");
        const std::filesystem::path job(made);
        std::ostringstream manifest;
        manifest << "{\"schema\":\"tilesim.sue.joint_window.v1\",\"source_mode\":\"synthetic_trace\","
                 << "\"release_semantics\":\"committed_causal_history_v1\",\"origin_ps\":" << q(std::to_string(origin)) << ",\"flows\":[";
        for (size_t i=0;i<history.size();++i) {
            const auto &f=history[i]; if (i) manifest << ',';
            manifest << "{\"phase_id\":"<<q(f.phase)<<",\"source\":"<<q(f.source)<<",\"destination\":"<<q(f.destination)
                     <<",\"bytes\":"<<f.bytes<<",\"vc\":0,\"role\":\"foreground\",\"release_ps\":"<<q(std::to_string(f.release))<<'}';
        }
        manifest << "]}";
        const auto input = job / "causal-history.json";
        { std::ofstream out(input); out << manifest.str(); if (!out) throw std::runtime_error("SUE_HISTORY_WRITE_FAILED"); }
        auto binding=binding_; binding.override_params.erase("dynamic_mode");
        binding.override_params["joint_window_manifest"]=input.string();
        binding.override_params["work_directory"]=job.string();
        SueFabricModule window; window.load_domain_spec(domain_,binding,topology_);
        auto context=c; context.logical_time_ps=origin+aligned;
        auto result=window.execute_transfer(r,context);
        if (!result.fallback_reason.empty()) return reject(result.fallback_reason);
        const auto actual = flows(window.cached_json_);
        if (actual.size()!=history.size()) return reject("SUE_HISTORY_FLOW_COUNT_MISMATCH");
        const auto state=file(window.last_job_directory_+"/states.csv");
        if (!causal_flows_.empty()) {
            const auto before=flows(causal_result_);
            for (const auto &f:causal_flows_)
                if (!actual.count(f.phase) || !before.count(f.phase) ||
                    Core::profile_json(actual.at(f.phase))!=Core::profile_json(before.at(f.phase)))
                    return reject("SUE_HISTORY_COMMITTED_RECEIVE_CHANGED");
            // A new command may affect its boundary and future, never the earlier state timeline.
            if (prefix(state,1000000+aligned)!=prefix(causal_states_,1000000+aligned))
                return reject("SUE_HISTORY_PRIOR_STATE_CHANGED");
        }
        auto doc=Core::JsonParser(window.cached_json_).parse();
        auto object=doc.as_object(); object.emplace("causal_config_sha256",Core::JsonValue{config,{}});
        const auto sealed=Core::profile_json(Core::JsonValue{object,{}});
        result.start_time_ps=c.logical_time_ps;
        result.queue_delay_ps += aligned-offset;
        result.resource_usage["native_sue_reconstructed_flows"]=static_cast<double>(history.size()-1);
        result.resource_usage["native_sue_new_flows"]=1;
        result.resource_usage["release_quantization_ps"]=static_cast<double>(aligned-offset);
        result.resource_usage["committed_receive_prefix_equal"]=1;
        result.resource_usage["sampled_state_prefix_equal"]=1;
        // Only now commit; every failure retains old history and public stats.
        causal_flows_=std::move(history); causal_origin_=origin;
        causal_result_=sealed; causal_states_=state; last_finish_=result.finish_time_ps;
        stats_.total_bytes+=static_cast<std::uint64_t>(r.message_bytes);
        stats_.total_queue_delay_us+=static_cast<double>(aligned-offset)/1e6;
        stats_.total_runtime_us+=static_cast<double>(result.finish_time_ps-c.logical_time_ps)/1e6;
        ++stats_.transfers_executed;
        return result;
    } catch (const std::exception &e) { return reject(std::string("SUE_CAUSAL_HISTORY_ERROR:")+e.what()); }
}
std::string SueFabricModule::export_causal_history() const {
    if (!causal_mode_ || causal_flows_.empty()) throw std::runtime_error("SUE_HISTORY_CHECKPOINT_EMPTY_OR_DISABLED");
    std::ostringstream s;
    s<<"{\"config_sha256\":"<<q(causal_config_sha())<<",\"origin_ps\":"<<q(std::to_string(causal_origin_))
     <<",\"last_finish_ps\":"<<q(std::to_string(last_finish_))<<",\"result\":"<<causal_result_
     <<",\"states_csv\":"<<q(causal_states_)<<",\"flows\":[";
    for(size_t i=0;i<causal_flows_.size();++i){const auto &f=causal_flows_[i];if(i)s<<',';
        s<<"{\"phase_id\":"<<q(f.phase)<<",\"source\":"<<q(f.source)<<",\"destination\":"<<q(f.destination)
         <<",\"bytes\":"<<f.bytes<<",\"requested_ps\":"<<q(std::to_string(f.requested))<<",\"release_ps\":"<<q(std::to_string(f.release))<<'}';}
    s<<"]}";
    const auto payload=s.str();
    if(causal_result_.size()>history_component_budget || causal_states_.size()>history_component_budget)
        throw std::runtime_error("SUE_HISTORY_COMPONENT_TOO_LARGE");
    if(payload.size()>history_payload_budget)throw std::runtime_error("SUE_HISTORY_PAYLOAD_TOO_LARGE");
    auto checkpoint = "{\"schema\":\"tilesim.sue.causal_history_checkpoint.v1\",\"payload\":"+q(payload)+",\"sha256\":"+q(Core::sha256_content(payload))+"}";
    if(checkpoint.size()>history_checkpoint_budget)throw std::runtime_error("SUE_HISTORY_CHECKPOINT_TOO_LARGE");
    return checkpoint;
}
void SueFabricModule::restore_causal_history(const std::string &text) {
    if(!causal_mode_ || !causal_flows_.empty() || text.size()>history_checkpoint_budget)throw std::runtime_error("SUE_HISTORY_RESTORE_DOMAIN_INVALID");
    const auto doc=Core::JsonParser(text).parse();const auto &outer=doc.as_object();
    const auto payload=Core::get_string(outer,"payload");
    if(payload.size()>history_payload_budget)throw std::runtime_error("SUE_HISTORY_PAYLOAD_TOO_LARGE");
    if(outer.size()!=3 || Core::get_string(outer,"schema")!="tilesim.sue.causal_history_checkpoint.v1" ||
       Core::get_string(outer,"sha256")!=Core::sha256_content(payload))throw std::runtime_error("SUE_HISTORY_CHECKSUM_INVALID");
    const auto parsed=Core::JsonParser(payload).parse();const auto &o=parsed.as_object();
    if(o.size()!=6)throw std::runtime_error("SUE_HISTORY_PAYLOAD_INVALID");
    if(Core::get_string(o,"config_sha256")!=causal_config_sha())throw std::runtime_error("SUE_HISTORY_CONFIG_CHANGED");
    auto candidate=*this;candidate.causal_origin_=number(o,"origin_ps");
    candidate.causal_result_=Core::profile_json(o.at("result"));candidate.causal_states_=Core::get_string(o,"states_csv");
    if(candidate.causal_result_.size()>history_component_budget || candidate.causal_states_.size()>history_component_budget)
        throw std::runtime_error("SUE_HISTORY_COMPONENT_TOO_LARGE");
    for(const auto &v:o.at("flows").as_array()){
        const auto &f=v.as_object();const auto bytes=Core::get_number(f,"bytes");
        if(!std::isfinite(bytes) || bytes<1 || bytes>1048576 || bytes!=std::floor(bytes))throw std::runtime_error("SUE_HISTORY_BYTES_INVALID");
        const auto requested=number(f,"requested_ps"),release=number(f,"release_ps");
        if(requested<candidate.causal_origin_ || requested-candidate.causal_origin_>100000000 ||
           release<requested || release-requested>999 || (release-candidate.causal_origin_)%1000)
            throw std::runtime_error("SUE_HISTORY_RELEASE_INVALID");
        candidate.causal_flows_.push_back({Core::get_string(f,"phase_id"),Core::get_string(f,"source"),Core::get_string(f,"destination"),static_cast<size_t>(bytes),requested,release});
    }
    if(candidate.causal_flows_.empty() || candidate.causal_flows_.size()>16)throw std::runtime_error("SUE_HISTORY_FLOW_BUDGET");
    const auto expected_result=candidate.causal_result_,expected_states=candidate.causal_states_;
    const auto saved_flows=candidate.causal_flows_;
    const auto old=flows(expected_result);
    if(old.size()!=saved_flows.size())throw std::runtime_error("SUE_HISTORY_FLOW_COUNT_MISMATCH");
    uint64_t prior=candidate.causal_origin_;std::set<std::string> identities;
    for(size_t i=0;i<saved_flows.size();++i){const auto &f=saved_flows[i];
        if((i==0 && f.requested!=candidate.causal_origin_) || f.requested<prior)
            throw std::runtime_error("SUE_HISTORY_CAUSAL_ORDER_INVALID");
        if(!identities.insert(f.phase).second || !old.count(f.phase))throw std::runtime_error("SUE_HISTORY_RESULT_MISSING");
        const auto &row=old.at(f.phase).as_object();
        if(Core::get_string(row,"source")!=f.source || Core::get_string(row,"destination")!=f.destination ||
           Core::get_number(row,"bytes")!=static_cast<double>(f.bytes) || number(row,"release_ps")!=f.release)
            throw std::runtime_error("SUE_HISTORY_DEMAND_MISMATCH");
        const auto offset=number(row,"completion_ps");
        if(offset>199000000 || offset>UINT64_MAX-candidate.causal_origin_)throw std::runtime_error("SUE_HISTORY_COMPLETION_INVALID");
        prior=candidate.causal_origin_+offset;
        if(prior<f.release)throw std::runtime_error("SUE_HISTORY_COMPLETION_INVALID");
    }
    if(prior!=number(o,"last_finish_ps"))throw std::runtime_error("SUE_HISTORY_COMPLETION_INVALID");
    const auto& last=saved_flows.back();candidate.causal_flows_.pop_back();
    candidate.stats_ = stats_;
    for(const auto &f:candidate.causal_flows_){
        if(!old.count(f.phase))throw std::runtime_error("SUE_HISTORY_RESULT_MISSING");
        const auto offset=number(old.at(f.phase).as_object(),"completion_ps");
        if(offset>199000000 || offset>UINT64_MAX-candidate.causal_origin_)throw std::runtime_error("SUE_HISTORY_COMPLETION_INVALID");
        const auto completion=candidate.causal_origin_+offset;
        if(completion<f.requested)throw std::runtime_error("SUE_HISTORY_COMPLETION_INVALID");
        candidate.last_finish_=completion;candidate.stats_.total_bytes+=static_cast<std::uint64_t>(f.bytes);
        candidate.stats_.total_runtime_us+=static_cast<double>(completion-f.requested)/1e6;
        candidate.stats_.total_queue_delay_us+=static_cast<double>(f.release-f.requested)/1e6;
        ++candidate.stats_.transfers_executed;
    }
    TransferRequest r;r.phase_id=last.phase;r.src_endpoints={last.source};r.dst_endpoints={last.destination};r.message_bytes=last.bytes;
    ExecutionContext c;c.logical_time_ps=last.requested;
    const auto result=candidate.execute_causal_transfer(r,c);
    if(!result.fallback_reason.empty())throw std::runtime_error("SUE_HISTORY_RECONSTRUCTION_FAILED:"+result.fallback_reason);
    if(candidate.causal_result_!=expected_result || candidate.causal_states_!=expected_states ||
       candidate.last_finish_!=number(o,"last_finish_ps"))throw std::runtime_error("SUE_HISTORY_RECONSTRUCTION_MISMATCH");
    for(size_t i=0;i<saved_flows.size();++i)
        if(saved_flows[i].release!=candidate.causal_flows_[i].release)throw std::runtime_error("SUE_HISTORY_RELEASE_MISMATCH");
    *this=std::move(candidate);
}
} // namespace TileSim::Fabric
