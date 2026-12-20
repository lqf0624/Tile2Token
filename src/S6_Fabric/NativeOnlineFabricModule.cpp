#include "S6_Fabric/NativeOnlineFabricModule.h"
#include "Core/JsonValue.h"
#include "S6_Fabric/UeSimLimits.h"
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <poll.h>
#include <queue>
#include <sstream>
#include <stdexcept>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace TileSim::Fabric {
namespace {
std::string quote(const std::string &value) {
    std::ostringstream out;
    out << '"';
    for (unsigned char c : value) {
        if (c == '"' || c == '\\')
            out << '\\' << c;
        else if (c < 32)
            out << "\\u00" << std::hex << std::setw(2) << std::setfill('0') << unsigned(c);
        else
            out << c;
    }
    out << '"';
    return out.str();
}
uint64_t integer(const Core::JsonObject &object, const std::string &key) {
    const auto &value = object.at(key);
    if (!value.is_string() || value.as_string().empty() ||
        value.as_string().find_first_not_of("0123456789") != std::string::npos)
        throw std::runtime_error("NATIVE_INTEGER_STRING_REQUIRED:" + key);
    return std::stoull(value.as_string());
}
uint64_t add(uint64_t a, uint64_t b) {
    if (a > std::numeric_limits<uint64_t>::max() - b)
        throw std::overflow_error("NATIVE_CLOCK_OVERFLOW");
    return a + b;
}
} // namespace

struct NativeOnlineFabricModule::Session {
    int fd = -1;
    pid_t pid = -1;
    std::string directory, buffered;
    std::ofstream transcript;
    bool closed = false;
    ~Session() {
        if (fd >= 0)
            ::close(fd);
        if (pid > 0) {
            int status = 0;
            // Reap/terminate only this session's own unreaped child.
            if (::waitpid(pid, &status, WNOHANG) == 0) {
                ::kill(pid, SIGTERM);
                for (int i = 0; i < 50; ++i) {
                    if (::waitpid(pid, &status, WNOHANG) == pid) {
                        pid = -1;
                        break;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
                if (pid > 0) {
                    ::kill(pid, SIGKILL);
                    ::waitpid(pid, &status, 0);
                }
            }
        }
    }
    void wait(short events, std::chrono::steady_clock::time_point deadline) {
        for (;;) {
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                                       deadline - std::chrono::steady_clock::now())
                                       .count();
            if (remaining <= 0)
                throw std::runtime_error("NATIVE_SESSION_TIMEOUT:" + directory);
            pollfd item{fd, events, 0};
            const int result = ::poll(&item, 1, static_cast<int>(remaining));
            if (result < 0 && errno == EINTR)
                continue;
            if (result <= 0 || !(item.revents & events))
                throw std::runtime_error("NATIVE_SESSION_IO_FAILED:" + directory);
            return;
        }
    }
    std::string read() {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        while (buffered.find('\n') == std::string::npos) {
            wait(POLLIN, deadline);
            char chunk[4096];
            const auto count = ::recv(fd, chunk, sizeof(chunk), 0);
            if (count < 0 && (errno == EINTR || errno == EAGAIN))
                continue;
            if (count <= 0)
                throw std::runtime_error("NATIVE_SESSION_CLOSED:" + directory);
            buffered.append(chunk, static_cast<size_t>(count));
            if (buffered.size() > 65536)
                throw std::runtime_error("NATIVE_RESPONSE_TOO_LARGE");
        }
        const auto split = buffered.find('\n');
        auto line = buffered.substr(0, split);
        buffered.erase(0, split + 1);
        transcript << "{\"response\":" << line << "}\n";
        transcript.flush();
        return line;
    }
    std::string exchange(const std::string &command) {
        if (closed)
            throw std::runtime_error("NATIVE_SESSION_ALREADY_CLOSED");
        transcript << "{\"command\":" << quote(command) << "}\n";
        transcript.flush();
        const auto line = command + '\n';
        size_t sent = 0;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        while (sent < line.size()) {
            wait(POLLOUT, deadline);
            const auto count = ::send(fd, line.data() + sent, line.size() - sent, MSG_NOSIGNAL);
            if (count < 0 && (errno == EINTR || errno == EAGAIN))
                continue;
            if (count <= 0)
                throw std::runtime_error("NATIVE_SEND_FAILED");
            sent += static_cast<size_t>(count);
        }
        return read();
    }
    void finish() {
        if (closed)
            return;
        const auto reply = Core::JsonParser(exchange("CLOSE")).parse();
        if (reply.as_object().count("error"))
            throw std::runtime_error("NATIVE_CLOSE_REJECTED");
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        for (;;) {
            int status = 0;
            const auto result = ::waitpid(pid, &status, WNOHANG);
            if (result == pid) {
                pid = -1;
                if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
                    throw std::runtime_error("NATIVE_EXIT_FAILED");
                closed = true;
                return;
            }
            if (result < 0 || std::chrono::steady_clock::now() >= deadline)
                throw std::runtime_error("NATIVE_EXIT_TIMEOUT");
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
};
NativeOnlineFabricModule::NativeOnlineFabricModule(const std::string &network_type)
    : backend_(network_type == "ue" ? Backend::SoftUe : Backend::SueSim) {
    if (network_type != "sue" && network_type != "ue")
        throw std::invalid_argument("NATIVE_NETWORK_TYPE_UNSUPPORTED");
}
NativeOnlineFabricModule::NativeOnlineFabricModule(Backend backend) : backend_(backend) {}
NativeOnlineFabricModule::~NativeOnlineFabricModule() = default;
std::string NativeOnlineFabricModule::module_id() const {
    switch (backend_) {
    case Backend::SueSim: return "sue_scale_up_online_des";
    case Backend::SoftUe: return "softue_scale_out_online_des";
    case Backend::UeSim: return "ue_sim_scale_out_online_des";
    }
    throw std::logic_error("unrecognized native Fabric backend");
}
FabricDomainKind NativeOnlineFabricModule::module_kind() const {
    return backend_ == Backend::SueSim ? FabricDomainKind::ScaleUp : FabricDomainKind::ScaleOut;
}
std::string NativeOnlineFabricModule::parameter(const std::string &key) const {
    const auto item = binding_.override_params.find(key);
    return item == binding_.override_params.end() ? "" : item->second;
}
void NativeOnlineFabricModule::load_domain_spec(const DomainSpec &domain,
                                                const ModuleBindingSpec &binding,
                                                const TopologySpec &topology) {
    if (session_)
        throw std::runtime_error("NATIVE_SESSION_REBIND_UNSUPPORTED");
    domain_ = domain;
    binding_ = binding;
    topology_ = topology;
    endpoints_.clear();
    links_.clear();
    hub_.clear();
    for (const auto &id : domain.member_devices) {
        const auto device = std::find_if(topology.devices.begin(), topology.devices.end(),
                                         [&](const auto &d) { return d.device_id == id; });
        if (device == topology.devices.end())
            throw std::runtime_error("NATIVE_DOMAIN_MEMBER_MISSING");
        if (device->device_type == "GPU" || device->device_type == "XPU")
            endpoints_.push_back(id);
        else if (hub_.empty())
            hub_ = id;
        else if (backend_ == Backend::SueSim)
            throw std::runtime_error("NATIVE_SINGLE_SWITCH_REQUIRED");
    }
    for (const auto &link : topology.links)
        if (link.domain_id == domain.domain_id ||
            (link.domain_id.empty() &&
             std::find(domain.member_devices.begin(), domain.member_devices.end(),
                       link.src_device) != domain.member_devices.end() &&
             std::find(domain.member_devices.begin(), domain.member_devices.end(),
                       link.dst_device) != domain.member_devices.end())) {
            if (std::find(domain.member_devices.begin(), domain.member_devices.end(),
                          link.src_device) == domain.member_devices.end() ||
                std::find(domain.member_devices.begin(), domain.member_devices.end(),
                          link.dst_device) == domain.member_devices.end())
                throw std::runtime_error("NATIVE_LINK_OUTSIDE_DOMAIN");
            const auto id =
                link.link_id.empty() ? link.src_device + "->" + link.dst_device : link.link_id;
            if (!links_.emplace(id, std::make_pair(link.src_device, link.dst_device)).second)
                throw std::runtime_error("NATIVE_LINK_ID_DUPLICATE");
        }
    stats_ = {};
    stats_.module_id = module_id();
    stats_.module_kind = backend_ != Backend::SueSim ? "scale_out" : "scale_up";
    stats_.fidelity_level = "des";
}
bool NativeOnlineFabricModule::causal_batch() const {
    return backend_ == Backend::UeSim && parameter("online_mode") == "causal_batch";
}
bool NativeOnlineFabricModule::validate_domain_spec(std::string &reason) const {
    const auto mode = parameter("online_mode");
    if (backend_ == Backend::UeSim && !mode.empty() && mode != "scalar" && !causal_batch()) {
        reason = "UE_SIM_ONLINE_MODE_INVALID";
        return false;
    }
    reason = backend_ != Backend::SueSim ? "NATIVE_UE_DOMAIN_SCOPE_INVALID"
                                   : "NATIVE_SUE_DOMAIN_SCOPE_INVALID";
    if (domain_.network_type != (backend_ == Backend::SueSim ? "sue" : "ue") || domain_.domain_type != module_kind() ||
        parameter("service_mode") != "native_online" || endpoints_.size() < 2 ||
        endpoints_.size() > (backend_ == Backend::UeSim ? UeSimLimits::endpoints : 16u) || (backend_ == Backend::SueSim && hub_.empty()) ||
        (backend_ != Backend::SueSim
             ? (domain_.member_devices.size() > (backend_ == Backend::UeSim ? UeSimLimits::nodes : 48u) ||
                links_.empty() || links_.size() > (backend_ == Backend::UeSim ? UeSimLimits::edges : 128u))
             : (domain_.member_devices.size() != endpoints_.size() + 1 ||
                links_.size() != endpoints_.size())) ||
        std::set<std::string>(domain_.member_devices.begin(), domain_.member_devices.end())
                .size() != domain_.member_devices.size())
        return false;
    for (const auto *key :
         {"python_executable", "adapter_script", "backend_executable", "work_directory"}) {
        if (parameter(key).empty() || !std::filesystem::path(parameter(key)).is_absolute()) {
            reason = std::string("NATIVE_ABSOLUTE_PATH_REQUIRED:") + key;
            return false;
        }
        if (std::string(key) != "work_directory" &&
            !std::filesystem::is_regular_file(parameter(key))) {
            reason = std::string("NATIVE_BACKEND_UNAVAILABLE:") + key;
            return false;
        }
    }
    reason.clear();
    return true;
}
FabricCapabilities NativeOnlineFabricModule::capabilities() const {
    if (backend_ == Backend::UeSim)
        return {{"bounded_routed_graph"}, {"native_ue_sim_ipdc_on_ns3_point_to_point_links"},
                {"explicit_failure_no_fallback"}};
    return {{backend_ != Backend::SueSim ? "bounded_routed_graph" : "homogeneous_single_switch_one_port"},
            {backend_ != Backend::SueSim ? "native_softue_protocol_on_declared_des_links"
                                   : "native_sue_dynamic_online"},
            {"explicit_failure_no_fallback"}};
}
std::string NativeOnlineFabricModule::preflight_transfer(const TransferRequest &request) const {
    if (request.src_endpoints.size() != 1 || request.dst_endpoints.size() != 1 ||
        request.src_endpoints == request.dst_endpoints || request.phase_id.empty())
        return "NATIVE_CONCRETE_UNICAST_REQUIRED";
    if (!request.message_bytes || request.message_bytes > 1048576 ||
        (backend_ == Backend::SueSim && request.message_bytes % 256))
        return backend_ != Backend::SueSim ? "NATIVE_UE_TRANSFER_BYTES_UNSUPPORTED"
                                     : "NATIVE_SUE_TRANSACTION_BYTES_UNSUPPORTED";
    for (const auto &endpoint : {request.src_endpoints.front(), request.dst_endpoints.front()})
        if (std::find(endpoints_.begin(), endpoints_.end(), endpoint) == endpoints_.end())
            return "NATIVE_ENDPOINT_OUTSIDE_DOMAIN";
    return {};
}
TransferPlan NativeOnlineFabricModule::plan_transfer(const TransferRequest &request) {
    return {request.phase_id + "::native_online", domain_.domain_id, module_id(), 0};
}
TransferResult NativeOnlineFabricModule::execute_transfer(const TransferRequest &,
                                                          const ExecutionContext &) {
    throw std::runtime_error("NATIVE_ONLINE_GLOBAL_DES_HOST_REQUIRED");
}
void NativeOnlineFabricModule::start(SimTime now) {
    std::string reason;
    if (!validate_domain_spec(reason))
        throw std::runtime_error(reason);
    auto session = std::make_unique<Session>();
    std::filesystem::create_directories(parameter("work_directory"));
    auto pattern = parameter("work_directory") + "/native-online-XXXXXX";
    if (!::mkdtemp(pattern.data()))
        throw std::runtime_error("NATIVE_WORK_DIRECTORY_FAILED");
    session->directory = pattern;
    session->transcript.open(pattern + "/protocol.jsonl");
    std::ofstream input(pattern + "/input.json");
    input << "{\"schema\":\"tilesim.native.online_input.v1\",\"network_type\":"
          << quote(domain_.network_type) << ",\"members\":[";
    for (size_t i = 0; i < endpoints_.size(); ++i) {
        if (i)
            input << ',';
        input << quote(endpoints_[i]);
    }
    input << "],\"links\":[";
    bool first = true;
    for (const auto &link : topology_.links) {
        const auto id =
            link.link_id.empty() ? link.src_device + "->" + link.dst_device : link.link_id;
        if (!links_.count(id))
            continue;
        if (!first)
            input << ',';
        first = false;
        input << "{\"source\":" << quote(link.src_device)
              << ",\"destination\":" << quote(link.dst_device)
              << ",\"bandwidth_gbps\":" << std::setprecision(17) << link.bandwidth_gbps
              << ",\"latency_us\":" << link.latency_us << '}';
    }
    input << "]}";
    input.close();
    if (!input || !session->transcript)
        throw std::runtime_error("NATIVE_EVIDENCE_WRITE_FAILED");
    int sockets[2];
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets))
        throw std::runtime_error("NATIVE_SOCKET_FAILED");
    const auto python = parameter("python_executable"), adapter = parameter("adapter_script"),
               backend = parameter("backend_executable");
    const auto response_fd = std::to_string(sockets[1]);
    session->pid = ::fork();
    if (session->pid == 0) {
        ::close(sockets[0]);
        const int log =
            ::open((pattern + "/native.log").c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
        if (log < 0 || ::dup2(sockets[1], STDIN_FILENO) < 0 || ::dup2(log, STDOUT_FILENO) < 0 ||
            ::dup2(log, STDERR_FILENO) < 0 || ::fcntl(sockets[1], F_SETFD, 0) < 0 ||
            ::setenv("TILESIM_NATIVE_RESPONSE_FD", response_fd.c_str(), 1))
            ::_exit(126);
        ::close(log);
        ::execl(python.c_str(), python.c_str(), adapter.c_str(), "--job", pattern.c_str(),
                "--backend", backend.c_str(), static_cast<char *>(nullptr));
        ::_exit(127);
    }
    ::close(sockets[1]);
    session->fd = sockets[0];
    if (session->pid < 0)
        throw std::runtime_error("NATIVE_FORK_FAILED");
    const auto flags = ::fcntl(session->fd, F_GETFL, 0);
    if (flags < 0 || ::fcntl(session->fd, F_SETFL, flags | O_NONBLOCK) < 0)
        throw std::runtime_error("NATIVE_NONBLOCK_FAILED");
    origin_ = now;
    session_ = std::move(session);
    const auto initial = consume(session_->read(), now);
    if (initial.progress.wake_ps || !initial.completed.empty())
        throw std::runtime_error("NATIVE_INITIAL_STATE_NOT_EMPTY");
}
FabricAsyncUpdate NativeOnlineFabricModule::consume(const std::string &raw, SimTime now) {
    const auto document = Core::JsonParser(raw).parse();
    const auto &object = document.as_object();
    if (const auto error = object.find("error"); error != object.end())
        throw std::runtime_error("NATIVE_RESPONSE_REJECTED:" + session_->directory + ":" +
                                 Core::get_string(object, "error"));
    if (Core::get_string(object, "schema") != "tilesim.native.online.v1" ||
        Core::get_string(object, "backend") !=
            (backend_ == Backend::UeSim ? "ue_sim" : backend_ == Backend::SoftUe ? "soft_ue" : "sue_sim"))
        throw std::runtime_error("NATIVE_RESPONSE_REJECTED:" + session_->directory);
    if (add(origin_, integer(object, "now_ps")) != now)
        throw std::runtime_error("NATIVE_CLOCK_MISMATCH");
    FabricAsyncUpdate update;
    update.progress.epoch = ++epoch_;
    if (backend_ != Backend::SueSim) {
        for (const auto &item : object.at("pressure_changes").as_array()) {
            const auto &value = item.as_object();
            const auto found = pending_.find(integer(value, "id"));
            if (found == pending_.end() || !value.at("blocked").is_bool())
                throw std::runtime_error("NATIVE_PRESSURE_INVALID");
            auto &transfer = found->second;
            const bool active = value.at("blocked").as_bool();
            if (active == transfer.pressured)
                throw std::runtime_error("NATIVE_PRESSURE_DUPLICATE");
            transfer.pressured = active;
            transfer.pressure_events.push_back({active ? FabricEventKind::CapacityPressureStart
                                                       : FabricEventKind::CapacityPressureEnd,
                                                transfer.request.phase_id, "",
                                                "native_protocol_admission", now, 0});
            update.pressure_changes.emplace_back(transfer.request.phase_id, active);
        }
    }
    for (const auto &item : object.at("completed").as_array()) {
        const auto &value = item.as_object();
        const auto id = integer(value, "id");
        const auto found = pending_.find(id);
        if (found == pending_.end())
            throw std::runtime_error("NATIVE_UNKNOWN_COMPLETION");
        const auto &transfer = found->second;
        const auto finish = add(origin_, integer(value, "finish_ps"));
        if (integer(value, "bytes") != transfer.request.message_bytes || finish != now ||
            finish < transfer.release)
            throw std::runtime_error("NATIVE_COMPLETION_CAUSALITY_OR_BYTES_INVALID");
        TransferResult result;
        result.start_time_ps = transfer.release;
        result.finish_time_ps = finish;
        result.elapsed_time_includes_queue_delay = true;
        // Aggregate elapsed time is observed. No unmeasured queue/service split.
        const auto source = transfer.request.src_endpoints.front();
        const auto target = transfer.request.dst_endpoints.front();
        std::map<std::string, std::set<std::string>> graph;
        for (const auto &[_, edge] : links_) {
            graph[edge.first].insert(edge.second);
            graph[edge.second].insert(edge.first);
        }
        std::map<std::string, std::vector<std::string>> paths{{source, {source}}};
        std::queue<std::string> frontier;
        frontier.push(source);
        while (!frontier.empty()) {
            auto at = frontier.front();
            frontier.pop();
            for (const auto &next : graph[at])
                if (!paths.count(next)) {
                    auto path = paths.at(at);
                    path.push_back(next);
                    paths[next] = std::move(path);
                    if (std::find(endpoints_.begin(), endpoints_.end(), next) == endpoints_.end())
                        frontier.push(next);
                }
        }
        if (!paths.count(target))
            throw std::runtime_error("NATIVE_ROUTE_MISSING");
        result.actual_path = paths.at(target);
        for (size_t hop = 1; hop < result.actual_path.size(); ++hop) {
            const auto &a = result.actual_path[hop - 1];
            const auto &b = result.actual_path[hop];
            const auto link = std::find_if(links_.begin(), links_.end(), [&](const auto &x) {
                return (x.second.first == a && x.second.second == b) ||
                       (x.second.first == b && x.second.second == a);
            });
            if (link == links_.end())
                throw std::runtime_error("NATIVE_PATH_INVALID");
            auto link_id = link->first;
            link_id.append("::").append(a).append("->").append(b);
            result.link_endpoints[link_id] = {a, b};
        }
        if (transfer.pressured)
            throw std::runtime_error("NATIVE_COMPLETION_STILL_PRESSURED");
        const auto &phase = transfer.request.phase_id;
        result.execution_events = {{FabricEventKind::Enqueue, phase, "", "", transfer.release, 0},
                                   {FabricEventKind::TransferComplete, phase, "", "", finish, 0}};
        result.execution_events.insert(result.execution_events.end(),
                                       transfer.pressure_events.begin(),
                                       transfer.pressure_events.end());
        stats_.total_bytes += static_cast<std::uint64_t>(transfer.request.message_bytes);
        stats_.total_runtime_us += static_cast<double>(finish - transfer.release) / 1e6;
        stats_.total_algorithm_rounds += static_cast<double>(transfer.request.collective_rounds);
        ++stats_.transfers_executed;
        update.completed.emplace_back(phase, std::move(result));
        pending_.erase(found);
    }
    const auto &next = object.at("next_ps");
    if (next.is_string()) {
        const auto wake = add(origin_, integer(object, "next_ps"));
        if (wake < now || pending_.empty())
            throw std::runtime_error("NATIVE_WAKE_INVALID");
        update.progress.wake_ps = wake;
    } else if (!next.is_null()) {
        throw std::runtime_error("NATIVE_WAKE_TYPE_INVALID");
    } else if (!pending_.empty())
        throw std::runtime_error("NATIVE_UNFINISHED_WITHOUT_WAKE");
    last_response_ = raw;
    return update;
}
FabricAsyncUpdate NativeOnlineFabricModule::submit_async(const TransferRequest &request,
                                                         SimTime now) {
    const auto error = preflight_transfer(request);
    if (!error.empty())
        throw std::runtime_error(error);
    const bool ipdc = backend_ == Backend::UeSim;
    if (ipdc && pending_.size() >= UeSimLimits::inflight)
        throw std::runtime_error("UE_SIM_INFLIGHT_BUDGET");
    if (submitted_.count(request.phase_id) ||
        submitted_.size() >= (ipdc ? UeSimLimits::submissions : 4096u) ||
        total_bytes_ + request.message_bytes > (ipdc ? UeSimLimits::session_bytes : 67108864ULL))
        throw std::runtime_error("NATIVE_SUBMISSION_ID_OR_BUDGET_INVALID");
    if (!session_)
        start(now);
    if (now < origin_)
        throw std::runtime_error("NATIVE_TIME_REGRESSION");
    const auto index = [&](const std::string &endpoint) {
        return std::distance(endpoints_.begin(),
                             std::find(endpoints_.begin(), endpoints_.end(), endpoint));
    };
    const auto id = ++sequence_;
    pending_.emplace(id, Pending{request, now, false, {}});
    submitted_.insert(request.phase_id);
    total_bytes_ += request.message_bytes;
    std::ostringstream command;
    command << id << ' ' << index(request.src_endpoints.front()) << ' '
            << index(request.dst_endpoints.front()) << ' ' << request.message_bytes;
    session_->transcript << "{\"submission\":{\"id\":" << quote(std::to_string(id))
                         << ",\"phase_id\":" << quote(request.phase_id)
                         << ",\"global_release_ps\":" << quote(std::to_string(now)) << "}}\n";
    if (causal_batch()) {
        if (!deferred_response_.empty() || (!queued_submissions_.empty() && batch_time_ != now))
            throw std::runtime_error("UE_SIM_BATCH_CAUSALITY");
        batch_time_ = now;
        queued_submissions_.push_back(command.str());
        return {};
    }
    return consume(session_->exchange("SUBMIT " + command.str() + " " +
                                      std::to_string(now - origin_)), now);
}

std::optional<NativeOnlineFabricModule::Window>
NativeOnlineFabricModule::close_timestamp(SimTime now, SimTime bound) {
    if (!causal_batch() || pending_.empty())
        return std::nullopt;
    if (!session_ || !deferred_response_.empty() || now < origin_ || bound <= now)
        throw std::runtime_error("UE_SIM_UNCLOSED_FRONTIER");
    if (!queued_submissions_.empty()) {
        if (batch_time_ != now)
            throw std::runtime_error("UE_SIM_BATCH_TIMESTAMP_MISMATCH");
        std::ostringstream line;
        line << "SUBMIT_BATCH " << now - origin_ << ' ' << queued_submissions_.size();
        for (const auto &item : queued_submissions_)
            line << ' ' << item;
        const auto status = consume(session_->exchange(line.str()), now);
        if (!status.completed.empty() || !status.pressure_changes.empty())
            throw std::runtime_error("UE_SIM_ZERO_DELAY_STATE_CHANGE");
        queued_submissions_.clear();
    }
    // With no outstanding host work the driver's one-second guard remains
    // the upper bound. A packet arriving before that bound ends the window.
    const auto limit = std::min<uint64_t>(bound - origin_, 1000000000000ULL);
    deferred_response_ = session_->exchange("ADVANCE_UNTIL " + std::to_string(limit));
    const auto reply = Core::JsonParser(deferred_response_).parse();
    const auto &obj = reply.as_object();
    if (obj.count("error"))
        throw std::runtime_error("UE_SIM_WINDOW_REJECTED:" + Core::get_string(obj, "error"));
    const auto finish = add(origin_, integer(obj, "now_ps"));
    if (finish <= now || finish > bound ||
        (finish < bound && obj.at("completed").as_array().empty() &&
         obj.at("pressure_changes").as_array().empty()))
        throw std::runtime_error("UE_SIM_INVALID_LOOKAHEAD");
    return Window{++epoch_, finish, integer(obj, "silent_ticks")};
}
FabricAsyncUpdate NativeOnlineFabricModule::advance_async(uint64_t epoch, SimTime now) {
    if (epoch != epoch_) {
        FabricAsyncUpdate stale;
        stale.progress.stale = true;
        return stale;
    }
    if (!session_ || now < origin_)
        throw std::runtime_error("NATIVE_WAKE_WITHOUT_SESSION");
    if (causal_batch()) {
        if (deferred_response_.empty())
            throw std::runtime_error("UE_SIM_MISSING_WINDOW");
        auto update = consume(deferred_response_, now);
        deferred_response_.clear();

        return update;
    }
    return consume(session_->exchange("ADVANCE " + std::to_string(now - origin_)), now);
}
std::string NativeOnlineFabricModule::async_evidence_json() const {
    return "{\"schema\":\"tilesim.native.online_host.v1\",\"network_type\":" +
           quote(domain_.network_type) +
           ",\"backend\":" + quote(backend_ == Backend::UeSim ? "UE-Sim" : backend_ == Backend::SoftUe ? "Soft-UE" : "SUE-Sim") +
           ",\"calibrated\":false,\"checkpoint_restore_supported\":false,\"origin_"
           "ps\":" +
           quote(std::to_string(origin_)) +
           ",\"work_directory\":" + quote(session_ ? session_->directory : "") +
           ",\"state\":" + (last_response_.empty() ? "null" : last_response_) + "}";
}
void NativeOnlineFabricModule::validate_execution_complete() const {
    if (!queued_submissions_.empty() || !deferred_response_.empty() || !pending_.empty() ||
        stats_.transfers_executed != submitted_.size())
        throw std::runtime_error("NATIVE_EXECUTION_INCOMPLETE");
    if (session_)
        session_->finish();
}
} // namespace TileSim::Fabric
