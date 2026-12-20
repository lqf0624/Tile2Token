#include "S6_Fabric/SueFabricModule.h"
#include "Core/JsonValue.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <csignal>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace TileSim::Fabric {
namespace {
std::string quote(const std::string &s) {
    std::ostringstream o;
    o << '"';
    for (unsigned char c : s) {
        if (c == '"' || c == '\\')
            o << '\\' << c;
        else if (c < 32)
            o << "\\u00" << std::hex << std::setw(2) << std::setfill('0')
              << static_cast<unsigned int>(c);
        else
            o << c;
    }
    o << '"';
    return o.str();
}
SimTime read_time(const Core::JsonObject &o, const std::string &key) {
    const auto &t = o.at(key);
    if (!t.is_string())
        throw std::runtime_error("SUE_TIME_MUST_BE_INTEGER_STRING");
    if (t.as_string().empty() || t.as_string().find_first_not_of("0123456789") != std::string::npos)
        throw std::runtime_error("SUE_TIME_INVALID");
    size_t end = 0;
    const auto n = std::stoull(t.as_string(), &end);
    if (end != t.as_string().size() || t.as_string().empty() || t.as_string()[0] == '-')
        throw std::runtime_error("SUE_TIME_INVALID");
    return n;
}
} // namespace
std::string SueFabricModule::parameter(const std::string &k) const {
    auto i = binding_.override_params.find(k);
    return i == binding_.override_params.end() ? "" : i->second;
}
void SueFabricModule::load_domain_spec(const DomainSpec &d, const ModuleBindingSpec &b,
                                       const TopologySpec &t) {
    domain_ = d;
    binding_ = b;
    topology_ = t;
    endpoints_.clear();
    causal_flows_.clear(); causal_result_.clear(); causal_states_.clear(); last_job_directory_.clear();
    causal_origin_ = 0;
    const auto mode = parameter("dynamic_mode");
    if (!mode.empty() && mode != "causal_history_v1" && mode != "online_step_v1")
        throw std::runtime_error("SUE_DYNAMIC_MODE_UNSUPPORTED");
    online_.reset(); online_mode_ = mode == "online_step_v1";
    causal_mode_ = mode == "causal_history_v1";
    native_llr_.clear();
    const auto reliability=parameter("online_native_llr");
    if(!reliability.empty()){
        if(!online_mode_||parameter("byte_identity")!="transaction_v1"||!parameter("transaction_padding").empty()||parameter("online_resource_budget").empty())
            throw std::runtime_error("SUE_LLR_SCOPE_UNSUPPORTED");
        if(reliability.size()>4096)throw std::runtime_error("SUE_LLR_POLICY_INVALID");
        const auto doc=Core::JsonParser(reliability).parse();
        if(!doc.is_object())throw std::runtime_error("SUE_LLR_POLICY_INVALID");
        const auto& o=doc.as_object();
        if(!o.count("schema")||!o.at("schema").is_string())throw std::runtime_error("SUE_LLR_POLICY_INVALID");
        const auto schema=o.at("schema").as_string();
        if(schema!="tilesim.sue.native_llr.v1"&&schema!="tilesim.sue.native_llr_stream.v1"&&schema!="tilesim.sue.native_llr_chain.v1")throw std::runtime_error("SUE_LLR_POLICY_INVALID");
        std::set<std::string> required={"schema","enabled","data_drop_count","ack_drop_count","timeout_ns","budget_ns"};
        if(schema=="tilesim.sue.native_llr_chain.v1"){
            required.insert("fault_hop");required.insert("fault_vc");native_llr_["chain"]=1;
            if(parameter("online_topology")!="two_switch_chain_v1")throw std::runtime_error("SUE_LLR_CHAIN_POLICY_REQUIRES_CHAIN");
        }
        if(o.size()!=required.size()&&o.size()!=required.size()+1)throw std::runtime_error("SUE_LLR_POLICY_INVALID");
        for(const auto& key:required)if(!o.count(key))throw std::runtime_error("SUE_LLR_POLICY_INVALID");
        if(!o.at("enabled").is_bool())throw std::runtime_error("SUE_LLR_POLICY_INVALID");
        if(schema!="tilesim.sue.native_llr.v1")native_llr_["stream"]=1;
        else if((!parameter("online_ports_per_endpoint").empty()&&parameter("online_ports_per_endpoint")!="1")||
                !parameter("online_switch_planes").empty()||!parameter("online_source_vcs").empty()||!parameter("online_qos_vcs").empty())throw std::runtime_error("SUE_LLR_SCOPE_UNSUPPORTED");
        if(o.size()!=required.size()&&(!native_llr_.count("stream")||!o.count("ack_drop_ordinal")))throw std::runtime_error("SUE_LLR_POLICY_INVALID");
        if(native_llr_.count("chain")){
            if(!o.at("fault_hop").is_string()||(o.at("fault_hop").as_string()!="a_to_b"&&o.at("fault_hop").as_string()!="b_to_a")||!o.at("fault_vc").is_number())throw std::runtime_error("SUE_LLR_CHAIN_FAULT_INVALID");
            const auto vc=o.at("fault_vc").as_number();
            if(!std::isfinite(vc)||vc<0||vc>1||vc!=std::floor(vc))throw std::runtime_error("SUE_LLR_CHAIN_FAULT_INVALID");
            native_llr_["fault_direction"]=o.at("fault_hop").as_string()=="b_to_a";native_llr_["fault_vc"]=static_cast<uint64_t>(vc);
        }
        if(o.count("ack_drop_ordinal")){
            const auto& value=o.at("ack_drop_ordinal");if(!value.is_number())throw std::runtime_error("SUE_LLR_POLICY_INVALID");const auto n=value.as_number();
            if(!std::isfinite(n)||n<1||n>1024||n!=std::floor(n))throw std::runtime_error("SUE_LLR_POLICY_INVALID");
            native_llr_["ack_drop_ordinal"]=static_cast<uint64_t>(n);
        }
        native_llr_["enabled"]=o.at("enabled").as_bool();
        for(const auto& key:{"data_drop_count","ack_drop_count","timeout_ns","budget_ns"}){
            const auto& value=o.at(key);if(!value.is_number())throw std::runtime_error("SUE_LLR_POLICY_INVALID");
            const auto n=value.as_number();if(!std::isfinite(n)||n<0||n>100000||n!=std::floor(n))throw std::runtime_error("SUE_LLR_POLICY_INVALID");
            native_llr_[key]=static_cast<uint64_t>(n);
        }
        if(native_llr_.count("ack_drop_ordinal")&&native_llr_.at("ack_drop_count")!=1)throw std::runtime_error("SUE_LLR_POLICY_INVALID");
        if(native_llr_["data_drop_count"]+native_llr_["ack_drop_count"]>1||(!native_llr_["enabled"]&&native_llr_["data_drop_count"]!=1)||
           native_llr_["timeout_ns"]<1000||native_llr_["timeout_ns"]>10000||native_llr_["budget_ns"]<=native_llr_["timeout_ns"]||native_llr_["budget_ns"]>100000)
            throw std::runtime_error("SUE_LLR_POLICY_INVALID");
    }
    const auto timing=parameter("online_timing_attribution");
    if(!timing.empty()&&(timing!="stage_spans_v1"||!native_llr_.count("chain")))throw std::runtime_error("SUE_STAGE_SCOPE_UNSUPPORTED");
    const auto gates=parameter("online_vc_gate_attribution");
    if(!gates.empty()&&(gates!="state_gates_v1"||timing!="stage_spans_v1"))throw std::runtime_error("SUE_GATE_SCOPE_UNSUPPORTED");
    const auto links=parameter("online_wait_link_attribution");
    if(!links.empty()&&(links!="wait_links_v1"||gates!="state_gates_v1"))throw std::runtime_error("SUE_WAIT_LINK_SCOPE_UNSUPPORTED");
    const auto shape=parameter("online_topology");
    if(shape.empty()&&!parameter("online_chain_switches").empty())throw std::runtime_error("SUE_CHAIN_POLICY_REQUIRED");
    if(!shape.empty()&&((shape!="two_switch_chain_v1"&&shape!="declared_graph_v1")||!online_mode_))throw std::runtime_error("SUE_TOPOLOGY_MODE_UNSUPPORTED");
    if(shape=="two_switch_chain_v1"&&((!native_llr_.empty()&&!native_llr_.count("chain"))||!parameter("online_switch_planes").empty()||
       !parameter("online_ports_per_endpoint").empty()||parameter("byte_identity")!="transaction_v1"||parameter("online_resource_budget").empty()))throw std::runtime_error("SUE_CHAIN_COMBINATION_UNSUPPORTED");
    if(shape=="declared_graph_v1"&&(!native_llr_.empty()||!parameter("online_switch_planes").empty()||!parameter("online_ports_per_endpoint").empty()||
       parameter("byte_identity")!="transaction_v1"||parameter("online_resource_budget").empty()))throw std::runtime_error("SUE_GRAPH_COMBINATION_UNSUPPORTED");
    const auto planes = parameter("online_switch_planes");
    if ((!planes.empty() && !online_mode_) ||
        (!online_mode_ && (!parameter("online_plane_switches").empty() || !parameter("online_source_planes").empty())))
        throw std::runtime_error("SUE_PLANE_POLICY_REQUIRES_ONLINE_MODE");
    if (!planes.empty() && planes != "2")
        throw std::runtime_error("SUE_SWITCH_PLANE_COUNT_UNSUPPORTED");
    if (planes.empty() && (!parameter("online_plane_switches").empty() || !parameter("online_source_planes").empty()))
        throw std::runtime_error("SUE_PLANE_POLICY_REQUIRES_TWO_PLANES");
    qos_vcs_.clear();
    const auto qos = parameter("online_qos_vcs");
    if (!qos.empty()) {
        if (!online_mode_)
            throw std::runtime_error("SUE_QOS_POLICY_REQUIRES_ONLINE_MODE");
        if (!parameter("online_source_vcs").empty())
            throw std::runtime_error("SUE_ONLINE_QOS_SOURCE_POLICY_CONFLICT");
        if (parameter("byte_identity") != "transaction_v1")
            throw std::runtime_error("SUE_ONLINE_QOS_REQUIRES_TRANSACTION_IDENTITY");
        if (qos.size() > 4096)
            throw std::runtime_error("SUE_ONLINE_QOS_POLICY_INVALID");
        const auto policy = Core::JsonParser(qos).parse();
        if (!policy.is_object() || policy.as_object().empty())
            throw std::runtime_error("SUE_ONLINE_QOS_POLICY_INVALID");
        for (const auto &[name, value] : policy.as_object()) {
            if (name.empty() || name.size() > 128 || !value.is_number())
                throw std::runtime_error("SUE_ONLINE_QOS_POLICY_INVALID");
            const auto vc = value.as_number();
            if (!std::isfinite(vc) || vc < 0 || vc > 3 || vc != std::floor(vc))
                throw std::runtime_error("SUE_ONLINE_QOS_POLICY_INVALID");
            qos_vcs_.emplace(name, static_cast<uint64_t>(vc));
        }
    }
    if (!online_mode_ && !parameter("online_source_vcs").empty())
        throw std::runtime_error("SUE_VC_POLICY_REQUIRES_ONLINE_MODE");
    if (!online_mode_ && (!parameter("online_ports_per_endpoint").empty() || !parameter("online_port_links").empty() || !parameter("online_resource_budget").empty()))
        throw std::runtime_error("SUE_PORT_POLICY_REQUIRES_ONLINE_MODE");
    if ((causal_mode_ || online_mode_) && !parameter("joint_window_manifest").empty())
        throw std::runtime_error("SUE_DYNAMIC_AND_PREDECLARED_CONFLICT");
    declared_.clear();
    joint_json_.clear();
    cached_json_.clear();
    origin_ = 0;
    native_attempted_ = false;
    stats_ = {};
    last_finish_ = 0;
    if (!parameter("joint_window_manifest").empty()) {
        const auto path = parameter("joint_window_manifest");
        if (!std::filesystem::path(path).is_absolute() || std::filesystem::file_size(path) > 65536)
            throw std::runtime_error("SUE_JOINT_MANIFEST_INVALID");
        std::ifstream f(path);
        std::ostringstream raw;
        raw << f.rdbuf();
        joint_json_ = raw.str();
        const auto doc = Core::JsonParser(joint_json_).parse();
        const auto &o = doc.as_object();
        if (Core::get_string(o, "schema") != "tilesim.sue.joint_window.v1" ||
            (Core::get_string(o, "release_semantics") != "predeclared_exogenous" &&
             Core::get_string(o, "release_semantics") != "committed_causal_history_v1") ||
            Core::get_string(o, "source_mode") != "synthetic_trace")
            throw std::runtime_error("SUE_JOINT_WINDOW_SCOPE_INVALID");
        origin_ = read_time(o, "origin_ps");
        std::vector<std::string> phases;
        for (const auto &v : o.at("flows").as_array()) {
            const auto &row = v.as_object();
            const auto count = Core::get_number(row, "bytes");
            DeclaredFlow flow;
            flow.phase = Core::get_string(row, "phase_id");
            flow.source = Core::get_string(row, "source");
            flow.destination = Core::get_string(row, "destination");
            flow.role = Core::get_string(row, "role");
            flow.release = read_time(row, "release_ps");
            if (flow.phase.empty() ||
                std::find(phases.begin(), phases.end(), flow.phase) != phases.end() ||
                (flow.role != "foreground" && flow.role != "background") || count <= 0 ||
                count > 1048576 || count != std::floor(count) || flow.release < origin_)
                throw std::runtime_error("SUE_JOINT_FLOW_INVALID");
            flow.bytes = static_cast<size_t>(count);
            phases.push_back(flow.phase);
            declared_.push_back(flow);
        }
        if (declared_.empty() || declared_.size() > 16 ||
            std::none_of(declared_.begin(), declared_.end(),
                         [](const auto &f) { return f.role == "foreground"; }))
            throw std::runtime_error("SUE_JOINT_FOREGROUND_REQUIRED");
    }
    for (const auto &device : t.devices)
        if ((device.device_type == "GPU" || device.device_type == "XPU") &&
            std::find(d.member_devices.begin(), d.member_devices.end(), device.device_id) !=
                d.member_devices.end())
            endpoints_.push_back(device.device_id);
    stats_.module_id = module_id();
    stats_.module_kind = "scale_up";
    stats_.fidelity_level = "des";
}
bool SueFabricModule::validate_domain_spec(std::string &reason) const {
    if(!native_llr_.empty()&&!native_llr_.count("stream")&&endpoints_.size()!=2){reason="SUE_LLR_TWO_ENDPOINTS_REQUIRED";return false;}
    if (domain_.domain_type != FabricDomainKind::ScaleUp || endpoints_.size() < 2 ||
        endpoints_.size() > 16 || (parameter("online_topology")=="declared_graph_v1" ?
        (domain_.member_devices.size()<=endpoints_.size()||domain_.member_devices.size()>endpoints_.size()+32) :
        domain_.member_devices.size() != endpoints_.size() + ((parameter("online_switch_planes")=="2"||parameter("online_topology")=="two_switch_chain_v1")?2:1))) {
        reason = "SUE_DOMAIN_SCOPE_INVALID";
        return false;
    }
    const std::vector<const char *> required = online_mode_
        ? std::vector<const char *>{"online_backend_executable", "work_directory"}
        : std::vector<const char *>{"python_executable", "adapter_script", "backend_executable", "work_directory"};
    for (const auto *k : required)
        if (parameter(k).empty() || !std::filesystem::path(parameter(k)).is_absolute()) {
            reason = std::string("SUE_ABSOLUTE_PATH_REQUIRED:") + k;
            return false;
        }
    for (const auto *k : required)
        if (std::string(k) != "work_directory" && !std::filesystem::is_regular_file(parameter(k))) {
            reason = std::string("SUE_BACKEND_UNAVAILABLE:") + k;
            return false;
        }
    reason.clear();
    return true;
}
FabricCapabilities SueFabricModule::capabilities() const {
    return {{parameter("online_topology")=="declared_graph_v1"?"declared_switch_graph":parameter("online_topology")=="two_switch_chain_v1"?"fixed_two_switch_chain":parameter("online_switch_planes")=="2"?"homogeneous_two_independent_switch_planes":"homogeneous_single_switch_one_port"},
            {online_mode_ ? "native_sue_persistent_step_inject" : causal_mode_ ? "native_sue_causal_serial_history" : "native_sue_closed_window"},
            {"explicit_failure_no_fallback"}};
}
std::string SueFabricModule::preflight_transfer(const TransferRequest &r) const {
    if(native_llr_.count("stream")&&(endpoints_.size()>4||r.message_bytes>65536))return "SUE_LLR_STREAM_SCOPE_REQUIRED";
    if(!native_llr_.empty()&&!native_llr_.count("stream")&&(endpoints_.size()!=2||r.src_endpoints!=std::vector<std::string>{endpoints_.front()}||r.dst_endpoints!=std::vector<std::string>{endpoints_.back()}||r.message_bytes!=256))
        return "SUE_LLR_SINGLE_TRANSACTION_SCOPE_REQUIRED";
    if (!qos_vcs_.empty() && !qos_vcs_.count(r.qos_class))
        return "SUE_ONLINE_QOS_CLASS_UNMAPPED";
    if (r.src_endpoints.size() != 1 || r.dst_endpoints.size() != 1 ||
        r.src_endpoints == r.dst_endpoints)
        return "SUE_CONCRETE_UNICAST_REQUIRED";
    const bool padded = online_mode_ && parameter("byte_identity") == "transaction_v1" && parameter("transaction_padding") == "zero_pad_256_v1";
    if (!r.message_bytes || r.message_bytes > 1048576 || (r.message_bytes % 256 && !padded))
        return "SUE_TRANSACTION_BYTES_UNSUPPORTED";
    for (const auto &e : {r.src_endpoints.front(), r.dst_endpoints.front()})
        if (std::find(endpoints_.begin(), endpoints_.end(), e) == endpoints_.end())
            return "SUE_ENDPOINT_OUTSIDE_DOMAIN";
    return {};
}
TransferPlan SueFabricModule::plan_transfer(const TransferRequest &r) {
    return {r.phase_id + "::sue", domain_.domain_id, module_id(), 0};
}
TransferResult SueFabricModule::execute_transfer(const TransferRequest &r,
                                                 const ExecutionContext &c) {
    if (online_mode_) throw std::runtime_error("SUE_ONLINE_REQUIRES_ASYNC_HOST");
    if (causal_mode_) return execute_causal_transfer(r, c);
    TransferResult result;
    result.start_time_ps = result.finish_time_ps = c.logical_time_ps;
    auto failure = [&](const std::string &why) {
        result.fallback_reason = why;
        return result;
    };
    const auto invalid = preflight_transfer(r);
    if (!invalid.empty())
        return failure(invalid);
    DeclaredFlow *selected = nullptr;
    if (!joint_json_.empty()) {
        for (auto &flow : declared_)
            if (flow.phase == r.phase_id && flow.role == "foreground")
                selected = &flow;
        if (!selected)
            return failure("SUE_UNDECLARED_DYNAMIC_TRANSFER");
        if (selected->consumed)
            return failure("SUE_DUPLICATE_FLOW_CONSUMPTION");
        if (selected->source != r.src_endpoints.front() ||
            selected->destination != r.dst_endpoints.front() ||
            selected->bytes != r.message_bytes || selected->release != c.logical_time_ps)
            return failure("SUE_DECLARED_RELEASE_OR_DEMAND_MISMATCH");
    } else if (stats_.transfers_executed)
        return failure("SUE_STATE_HANDOFF_NOT_IMPLEMENTED");
    bool launched = false;
    try {
        std::string reason;
        if (!validate_domain_spec(reason))
            return failure(reason);
        if (cached_json_.empty()) {
            if (native_attempted_)
                return failure("SUE_FAILED_WINDOW_CANNOT_RESTART");
            native_attempted_ = true;
            launched = true;
            std::filesystem::create_directories(parameter("work_directory"));
            std::string pattern = parameter("work_directory") + "/window-XXXXXX";
            std::vector<char> p(pattern.begin(), pattern.end());
            p.push_back('\0');
            const auto made = mkdtemp(p.data());
            if (!made)
                throw std::runtime_error("SUE_JOB_DIRECTORY_FAILED");
            const std::filesystem::path job(made);
            last_job_directory_ = job.string();
            std::ofstream input(job / "input.json");
            input << "{\"schema\":\"tilesim.sue.window.v1\",\"source\":"
                  << quote(r.src_endpoints.front())
                  << ",\"destination\":" << quote(r.dst_endpoints.front())
                  << ",\"phase_id\":" << quote(r.phase_id) << ",\"bytes\":" << r.message_bytes
                  << ",\"members\":[";
            for (size_t i = 0; i < endpoints_.size(); ++i) {
                if (i)
                    input << ',';
                input << quote(endpoints_[i]);
            }
            input << "],\"links\":[";
            bool first = true;
            for (const auto &l : topology_.links) {
                if (l.domain_id != domain_.domain_id)
                    continue;
                if (!first)
                    input << ',';
                first = false;
                input << "{\"source\":" << quote(l.src_device)
                      << ",\"destination\":" << quote(l.dst_device)
                      << ",\"bandwidth_gbps\":" << std::setprecision(17) << l.bandwidth_gbps
                      << ",\"latency_us\":" << l.latency_us << '}';
            }
            input << "]";
            if (selected)
                input << ",\"joint_window\":" << joint_json_;
            input << "}";
            input.close();
            const auto python = parameter("python_executable"),
                       script = parameter("adapter_script"),
                       backend = parameter("backend_executable"), folder = job.string(),
                       child_out = (job / "adapter.stdout").string(),
                       child_err = (job / "adapter.stderr").string();
            const pid_t pid = fork();
            if (pid < 0)
                throw std::runtime_error("SUE_PROCESS_CREATE_FAILED");
            if (pid == 0) {
                setpgid(0, 0);
                const int out = open(child_out.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600),
                          err = open(child_err.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
                if (out < 0 || err < 0)
                    _exit(127);
                dup2(out, STDOUT_FILENO);
                dup2(err, STDERR_FILENO);
                close(out);
                close(err);
                execl(python.c_str(), python.c_str(), script.c_str(), "--job", folder.c_str(),
                      "--backend", backend.c_str(), static_cast<char *>(nullptr));
                _exit(127);
            }
            setpgid(pid, pid);
            int status = 0;
            bool exited = false;
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(65);
            while (std::chrono::steady_clock::now() < deadline) {
                const auto w = waitpid(pid, &status, WNOHANG);
                if (w == pid) {
                    exited = true;
                    break;
                }
                if (w < 0)
                    break;
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            if (!exited) {
                kill(-pid, SIGKILL);
                waitpid(pid, &status, 0);
                return failure("SUE_BACKEND_TIMEOUT");
            }
            if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
                return failure("SUE_BACKEND_FAILED:" + folder);
            const auto output = job / "result.json";
            if (std::filesystem::file_size(output) > 2097152)
                throw std::runtime_error("SUE_RESULT_TOO_LARGE");
            std::ifstream f(output);
            std::ostringstream text;
            text << f.rdbuf();
            cached_json_ = text.str();
        }
        const auto document = Core::JsonParser(cached_json_).parse();
        const auto *object = &document.as_object();
        if (selected) {
            if (Core::get_string(*object, "schema") != "tilesim.sue.joint_result.v1" ||
                read_time(*object, "origin_ps") != origin_ ||
                Core::get_number(*object, "native_process_count") != 1)
                throw std::runtime_error("SUE_JOINT_RESULT_INVALID");
            const Core::JsonObject *match = nullptr;
            for (const auto &v : object->at("flows").as_array()) {
                const auto &row = v.as_object();
                if (Core::get_string(row, "phase_id") == r.phase_id) {
                    if (match)
                        throw std::runtime_error("SUE_DUPLICATE_RESULT_FLOW");
                    match = &row;
                }
            }
            if (!match || Core::get_string(*match, "source") != selected->source ||
                Core::get_string(*match, "destination") != selected->destination ||
                read_time(*match, "release_ps") != selected->release)
                throw std::runtime_error("SUE_JOINT_RESULT_IDENTITY_INVALID");
            object = match;
        }
        const auto &o = *object;
        if ((!selected && Core::get_string(o, "schema") != "tilesim.sue.result.v1") ||
            Core::get_string(o, "phase_id") != r.phase_id ||
            Core::get_number(o, "received_bytes") != static_cast<double>(r.message_bytes))
            throw std::runtime_error("SUE_RESULT_IDENTITY_OR_BYTES_INVALID");
        const auto completion = read_time(o, "completion_ps");
        const SimTime release_offset = selected ? c.logical_time_ps - origin_ : 0;
        if (completion <= release_offset)
            throw std::runtime_error("SUE_COMPLETION_BEFORE_RELEASE");
        const auto duration = completion - release_offset;
        if (!duration || duration > std::numeric_limits<SimTime>::max() - c.logical_time_ps)
            throw std::runtime_error("SUE_COMPLETION_TIME_INVALID");
        result.finish_time_ps = c.logical_time_ps + duration;
        result.service_delay_ps = duration;
        size_t received = 0;
        SimTime previous = 0;
        for (const auto &item : o.at("receives").as_array()) {
            const auto &row = item.as_object();
            const auto absolute = read_time(row, "time_ps");
            if (absolute < release_offset)
                throw std::runtime_error("SUE_RECEIVE_BEFORE_RELEASE");
            const auto t = absolute - release_offset;
            const auto bytes = Core::get_number(row, "payload_bytes");
            if (t > duration || t < previous || bytes <= 0 ||
                bytes > static_cast<double>(r.message_bytes) || bytes != std::floor(bytes))
                throw std::runtime_error("SUE_RECEIVE_EVENT_INVALID");
            received += static_cast<size_t>(bytes);
            previous = t;
            result.execution_events.push_back({FabricEventKind::ServiceComplete, r.phase_id,
                                               "sue::destination", r.dst_endpoints.front(),
                                               c.logical_time_ps + t, 0});
        }
        if (received != r.message_bytes || previous != duration)
            throw std::runtime_error("SUE_RECEIVE_CONSERVATION_INVALID");
        result.execution_events.push_back({FabricEventKind::TransferComplete, r.phase_id,
                                           "sue::destination", r.dst_endpoints.front(),
                                           result.finish_time_ps, 0});
        result.actual_path = {r.src_endpoints.front(), Core::get_string(o, "switch"),
                              r.dst_endpoints.front()};
        result.resource_usage["received_bytes"] = static_cast<double>(r.message_bytes);
        result.resource_usage["native_sue_windows"] = launched ? 1 : 0;
        result.resource_usage["joint_window_flows"] = static_cast<double>(declared_.size());
        if (selected)
            selected->consumed = true;
        result.resource_usage["queue_breakdown_observed"] = 0;
        last_finish_ = result.finish_time_ps;
        stats_.total_bytes += static_cast<std::uint64_t>(r.message_bytes);
        stats_.total_runtime_us += static_cast<double>(duration) / 1e6;
        ++stats_.transfers_executed;
        return result;
    } catch (const std::exception &e) {
        return failure(std::string("SUE_BACKEND_CONTRACT_ERROR:") + e.what());
    }
}
void SueFabricModule::validate_execution_complete() const {
    if (online_mode_) validate_online_complete();
    for (const auto &f : declared_)
        if (f.role == "foreground" && !f.consumed)
            throw std::runtime_error("SUE_UNCONSUMED_FOREGROUND:" + f.phase);
}
std::string SueFabricModule::export_debug_state() const {
    return std::string("backend=") + (causal_mode_ ? "native_sue_causal_history" : "native_sue_closed_window") +
           ",causal_flows=" + std::to_string(causal_flows_.size()) +
           ",last_finish_ps=" + std::to_string(last_finish_);
}
} // namespace TileSim::Fabric
