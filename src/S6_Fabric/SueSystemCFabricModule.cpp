#include "S6_Fabric/SueSystemCFabricModule.h"
#include "S6_Fabric/SueSystemCJson.h"
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <set>
#include <spawn.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

extern char **environ;

namespace TileSim::Fabric {
namespace {
using namespace SueJson;

// Window offsets and response validation use the same requested unit.
SimTime tick_ps(const JsonObject &request) {
    const auto it = request.find("hardware");
    if (it == request.end() || !it->second.as_object().count("cycle_ns"))
        return 4000;
    const auto cycle = unsigned_value(it->second.as_object().at("cycle_ns"), "SUE_INVALID_CLOCK");
    if (cycle < 1 || cycle > 64)
        throw std::runtime_error("SUE_INVALID_CLOCK");
    return static_cast<SimTime>(cycle) * 1000;
}

JsonObject invoke(const JsonObject &request) {
    const auto tick = tick_ps(request);
    // Executable is set by the operator, never by a topology or a request.
    const char *path = std::getenv("TILESIM_SUE_CLI");
    if (!path || *path != '/')
        throw std::runtime_error("SUE_EXECUTABLE_REQUIRED");
    using File = std::unique_ptr<FILE, decltype(&std::fclose)>;
    File input(std::tmpfile(), std::fclose), output(std::tmpfile(), std::fclose);
    const auto bytes = dump(request);
    if (!input || !output ||
        std::fwrite(bytes.data(), 1, bytes.size(), input.get()) != bytes.size() ||
        std::fseek(input.get(), 0, SEEK_SET))
        throw std::runtime_error("SUE_IO");
    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions))
        throw std::runtime_error("SUE_SPAWN_INIT");
    char backend[] = "backend", run[] = "run";
    char *args[] = {const_cast<char *>(path), backend, run, nullptr};
    posix_spawnattr_t attr;
    if (posix_spawnattr_init(&attr)) {
        posix_spawn_file_actions_destroy(&actions);
        throw std::runtime_error("SUE_SPAWN_ATTR");
    }
    pid_t pid;
    const int failure = posix_spawn_file_actions_adddup2(&actions, fileno(input.get()), 0) ||
                        posix_spawn_file_actions_adddup2(&actions, fileno(output.get()), 1) ||
                        posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP) ||
                        posix_spawnattr_setpgroup(&attr, 0) ||
                        posix_spawn(&pid, path, &actions, &attr, args, environ);
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&actions);
    if (failure)
        throw std::runtime_error("SUE_SPAWN");
    int status;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(330);
    for (;;) {
        const auto result = waitpid(pid, &status, WNOHANG);
        if (result == pid)
            break;
        if (result < 0 && errno != EINTR)
            throw std::runtime_error("SUE_WAIT");
        if (std::chrono::steady_clock::now() >= deadline) {
            kill(-pid, SIGKILL);
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
            }
            throw std::runtime_error("SUE_TIMEOUT");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    if (std::fseek(output.get(), 0, SEEK_END))
        throw std::runtime_error("SUE_IO");
    const auto length = std::ftell(output.get());
    if (length < 0 || length > 8L * 1024 * 1024)
        throw std::runtime_error("SUE_RESPONSE_SIZE");
    std::rewind(output.get());
    std::string body(static_cast<size_t>(length), '\0');
    if (std::fread(body.data(), 1, body.size(), output.get()) != body.size())
        throw std::runtime_error("SUE_IO");
    JsonObject response;
    try {
        auto parsed = Core::JsonParser(body).parse();
        if (!parsed.is_object())
            throw std::runtime_error("expected object");
        response = std::move(std::get<JsonObject>(parsed.value));
    } catch (const std::exception &) {
        throw std::runtime_error("SUE_FAILED: invalid JSON");
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) || Core::get_string(response, "status") != "ok")
        throw std::runtime_error("SUE_FAILED: " +
                                 Core::get_string(response, "error", "invalid status"));
    for (const auto *field :
         {"schema", "run_id", "request_id", "fragment_id", "domain_id", "collective_id",
          "participants", "ready_ps", "input_bytes_per_rank", "hardware_profile"})
        if (!response.count(field) || dump(response.at(field)) != dump(request.at(field)))
            throw std::runtime_error("SUE_RESPONSE_IDENTITY");
    if (response.at("operation").as_string() != request.at("kind").as_string() ||
        response.at("source").as_string() != request.at("mode").as_string() ||
        unsigned_value(response.at("tick_ps")) != tick)
        throw std::runtime_error("SUE_RESPONSE_CLOCK_OR_KIND");
    const auto &hw = response.at("effective_hardware").as_object();
    if (unsigned_value(hw.at("cycle_ns")) != tick / 1000)
        throw std::runtime_error("SUE_RESPONSE_HARDWARE");
    const auto hardware = request.find("hardware");
    if (hardware != request.end()) {
        for (const auto &[k, v] : hardware->second.as_object())
            if (dump(hw.at(k)) != dump(v))
                throw std::runtime_error("SUE_RESPONSE_HARDWARE");
    }
    if (request.at("hardware_profile").as_string() == "suet-v1" &&
        (hardware == request.end() || !hardware->second.as_object().count("mtu")) &&
        unsigned_value(hw.at("mtu")) != 2048)
        throw std::runtime_error("SUE_DEFAULT_MTU");
    return response;
}

class SystemCModule final : public GenericFabricModule {
    DomainSpec domain;
    ModuleBindingSpec config;
    ModuleStats stats;
    std::string hub;
    std::set<std::string> ranks, linked, completed;
    SimTime free_at = 0;
    // A declared joint window closes only after all of its groups are causally ready.
    struct Submission {
        TransferRequest request;
        SimTime ready;
    };
    std::vector<Submission> pending;
    uint64_t generation = 0;
    size_t groups = 1;
    std::vector<std::string> order;

    std::string param(const std::string &key, const std::string &fallback) const {
        auto i = config.override_params.find(key);
        return i == config.override_params.end() ? fallback : i->second;
    }

  public:
    SystemCModule()
        : GenericFabricModule(systemc_name, FabricDomainKind::ScaleUp, FidelityLevel::DES) {
        stats.module_id = systemc_name;
        stats.module_kind = "scale_up";
        stats.fidelity_level = "des";
    }
    void load_domain_spec(const DomainSpec &d, const ModuleBindingSpec &b,
                          const TopologySpec &t) override {
        if (!domain.domain_id.empty())
            throw std::runtime_error("SUE_DOMAIN_ALREADY_LOADED");
        domain = d;
        config = b;
        if (config.config_profile.empty())
            config.config_profile = "suet-v1";
        const auto width = param("window_groups", "1");
        if (width != "1" && width != "2" && width != "4")
            throw std::runtime_error("SUE_WINDOW_WIDTH");
        groups = std::stoul(width);
        for (const auto &v : t.devices) {
            if (std::find(d.member_devices.begin(), d.member_devices.end(), v.device_id) ==
                d.member_devices.end())
                continue;
            if (v.device_type == "SWITCH") {
                if (!hub.empty())
                    throw std::runtime_error("SUE_SINGLE_SWITCH_REQUIRED");
                hub = v.device_id;
            } else {
                order.push_back(v.device_id);
                ranks.insert(v.device_id);
            }
        }
        for (const auto &l : t.links) {
            if (!l.domain_id.empty() && l.domain_id != d.domain_id)
                continue;
            if (l.src_device == hub)
                linked.insert(l.dst_device);
            if (l.dst_device == hub)
                linked.insert(l.src_device);
        }
    }
    bool validate_domain_spec(std::string &reason) const override {
        if ((!config.module_version.empty() && config.module_version != "1" &&
             config.module_version != "1.0") ||
            (ranks.size() != 2 && ranks.size() != 4 && ranks.size() != 16 && ranks.size() != 32 &&
             ranks.size() != 64)) {
            reason = "SUE_INVALID_VERSION_OR_SCALE";
            return false;
        }
        for (const auto &[key, value] : config.override_params)
            if (key != "sue_options" && key != "endpoint_offload" && key != "switch_offload" &&
                key != "mode" && key != "detail" && key != "policy" && key != "window_groups") {
                reason = "SUE_UNKNOWN_PARAMETER:" + key;
                return false;
            }
        for (const auto key : {"endpoint_offload", "switch_offload"}) {
            const auto value = param(key, "false");
            if (value != "false" && value != "true") {
                reason = "SUE_BOOLEAN_REQUIRED";
                return false;
            }
            if (config.override_params.count(key) && config.override_params.count("policy")) {
                reason = "SUE_CONFLICTING_OFFLOAD_POLICY";
                return false;
            }
        }
        if (domain.domain_id.empty() || domain.default_fidelity != FidelityLevel::DES ||
            domain.module_binding != systemc_name || config.module_name != systemc_name ||
            config.module_kind != FabricDomainKind::ScaleUp) {
            reason = "SUE_DOMAIN_BINDING";
            return false;
        }
        if (hub.empty() || ranks.empty() || ranks != linked || config.config_profile.empty() ||
            ranks.size() + 1 != domain.member_devices.size() ||
            domain.domain_type != FabricDomainKind::ScaleUp) {
            reason = "SUE_EXPECTED_ONE_CONNECTED_SWITCH_AND_PROFILE";
            return false;
        }
        return true;
    }
    FabricCapabilities capabilities() const override {
        return {{"single_switch"},
                {"whole_group_bf16_sum", "tilesim_partitioned_copy", "moe_tensor"},
                {"fail_closed"}};
    }
    ModuleStats collect_stats() const override {
        return stats;
    }
    std::string preflight_transfer(const TransferRequest &r) const override {
        const std::set<std::string> members(r.src_endpoints.begin(), r.src_endpoints.end());
        if (r.algorithm_hint != "whole_group" || r.src_endpoints != r.dst_endpoints ||
            r.participant_count != members.size() || r.src_endpoints.size() != members.size() ||
            (!async_enabled() && members != ranks) ||
            !std::includes(ranks.begin(), ranks.end(), members.begin(), members.end()) ||
            (!copy_op(r) && r.collective_type != "reducescatter" &&
             r.collective_type != "allreduce" && r.collective_type != "moe_tensor") ||
            !r.message_bytes || (!copy_op(r) && r.message_bytes % 512) ||
            (copy_op(r) && async_enabled()) || r.collective_id.empty())
            return "SUE_INVALID_GROUP_OR_SHAPE";
        return {};
    }
    bool async_enabled() const override {
        return groups > 1;
    }
    void validate_execution_complete() const override {
        if (!pending.empty())
            throw std::runtime_error("SUE_INCOMPLETE_WINDOW");
    }
    FabricAsyncUpdate submit_async(const TransferRequest &r, SimTime now) override {
        if (!async_enabled() || !preflight_transfer(r).empty() || pending.size() >= groups ||
            now < free_at || !completed.insert(r.collective_id).second)
            throw std::runtime_error("SUE_WINDOW_NOT_READY_OR_DUPLICATE");
        if (!pending.empty()) {
            const auto &base = pending.front().request;
            if (r.message_bytes != base.message_bytes ||
                r.collective_type != base.collective_type ||
                r.participant_count != base.participant_count || now < pending.back().ready)
                throw std::runtime_error("SUE_MIXED_WINDOW");
        }
        pending.push_back({r, now});
        FabricAsyncUpdate update;
        if (pending.size() == groups) {
            update.progress.epoch = ++generation;
            update.progress.wake_ps = now;
        }
        return update;
    }
    FabricAsyncUpdate advance_async(uint64_t epoch, SimTime now) override {
        if (epoch != generation || pending.size() != groups || now != pending.back().ready)
            throw std::runtime_error("SUE_WINDOW_EPOCH");
        const auto origin = pending.front().ready;
        auto q = request_json(pending.front().request, origin);
        q["participants"] = strings(order);
        const auto tick = tick_ps(q);
        JsonArray teams, offsets;
        for (const auto &item : pending) {
            JsonArray team;
            for (const auto &id : item.request.src_endpoints)
                team.push_back(number(static_cast<size_t>(
                    std::find(order.begin(), order.end(), id) - order.begin())));
            teams.push_back({std::move(team), {}});
            const auto delta = item.ready - origin;
            offsets.push_back(number(delta / tick + (delta % tick != 0)));
        }
        q["teams"] = {std::move(teams), {}};
        q["offsets_ticks"] = {std::move(offsets), {}};
        const auto answer = invoke(q);
        const auto &group_ticks = answer.at("group_visible_ticks");
        if (!group_ticks.is_array())
            throw std::runtime_error("SUE_WINDOW_TICK_TYPE");
        std::vector<SimTime> ends;
        for (const auto &value : group_ticks.as_array())
            ends.push_back(unsigned_value(value, "SUE_WINDOW_TICK_TYPE"));
        if (ends.size() != groups || *std::max_element(ends.begin(), ends.end()) !=
                                         unsigned_value(answer.at("visible_ticks")))
            throw std::runtime_error("SUE_WINDOW_COMPLETION");
        FabricAsyncUpdate update;
        for (size_t i = 0; i < groups; ++i) {
            const auto &item = pending[i];
            auto out = make_result(item.request, item.ready, origin, answer, i, ends[i]);
            if (out.finish_time_ps < now)
                throw std::runtime_error("SUE_WINDOW_REQUIRES_EARLIER_FEEDBACK");
            update.completed.emplace_back(item.request.phase_id, std::move(out));
        }
        pending.clear();
        return update;
    }
    TransferResult execute_transfer(const TransferRequest &r,
                                    const ExecutionContext &ctx) override {
        if (async_enabled())
            throw std::runtime_error("SUE_NEEDS_ASYNC_HOST");
        const auto why = preflight_transfer(r);
        if (!why.empty())
            throw std::runtime_error(why + " " + r.collective_type + "/" + r.algorithm_hint +
                                     " participants=" + std::to_string(r.participant_count) +
                                     " bytes=" + std::to_string(r.message_bytes));
        if (!completed.insert(r.collective_id).second)
            throw std::runtime_error("SUE_DUPLICATE");
        const auto start = std::max(ctx.logical_time_ps, free_at);
        return make_result(r, ctx.logical_time_ps, start,
                           invoke(request_json(r, ctx.logical_time_ps)), 0, 0);
    }

  private:
    static bool copy_op(const TransferRequest &r) {
        return r.collective_type == "allgather" || r.collective_type == "alltoall";
    }
    std::string strategy() const {
        const bool ep = param("endpoint_offload", "false") == "true";
        const bool sw = param("switch_offload", "false") == "true";
        return param("policy", ep ? (sw ? "hybrid" : "endpoint") : (sw ? "switch" : "gpu"));
    }
    JsonObject request_json(const TransferRequest &r, SimTime ready) const {
        const auto policy = copy_op(r) ? std::string("copy") : strategy();
        JsonObject q = {{"schema", str("sue.scale_up.v1")},
                        {"request_id", str(r.request_id)},
                        {"run_id", str(std::to_string(getpid()))},
                        {"domain_id", str(domain.domain_id)},
                        {"fragment_id", str(r.phase_id)},
                        {"collective_id", str(r.collective_id)},
                        {"kind", str(r.collective_type)},
                        {"reduction", str("sum")},
                        {"dtype", str("bf16")},
                        {"layout", str("two_batches_block_cyclic_256B")},
                        {"sync", str("group_barrier")},
                        {"input_bytes_per_rank", number(r.message_bytes)},
                        {"participants", strings(r.src_endpoints)},
                        {"ready_ps", number(ready)},
                        {"hardware_profile", str(config.config_profile)},
                        {"policy", str(policy)},
                        {"mode", str(param("mode", "live"))},
                        {"detail", str(param("detail", "summary"))}};
        if (!config.override_params.count("policy")) {
            q.erase("policy");
            for (const auto key : {"endpoint_offload", "switch_offload"})
                q[key] = {param(key, "false") == "true", {}};
        }
        if (config.override_params.count("sue_options")) {
            const auto options = Core::JsonParser(param("sue_options", "{}")).parse();
            if (!options.is_object())
                throw std::runtime_error("SUE_OPTIONS_OBJECT");
            for (const auto &[k, v] : options.as_object()) {
                if (k != "hardware" && k != "switch_percent" &&
                    !(k == "tensor" && r.collective_type == "moe_tensor"))
                    throw std::runtime_error("SUE_OPTION_UNSUPPORTED:" + k);
                q[k] = v;
            }
        }
        if (r.collective_type == "moe_tensor") {
            if (!q.count("tensor") || async_enabled())
                throw std::runtime_error("SUE_TENSOR_REQUEST");
            q["layout"] = str("routed_bf16_two_batches");
            q["reduction"] = str("weighted");
        }
        if (copy_op(r)) {
            q.erase("policy");
            q.erase("switch_percent");
            q["endpoint_offload"] = q["switch_offload"] = JsonValue{false, {}};
            q["reduction"] = str("none");
            q["layout"] = str("tilesim_partitioned_copy");
        }
        return q;
    }
    TransferResult make_result(const TransferRequest &r, SimTime ready, SimTime origin,
                               const JsonObject &answer, size_t group, SimTime end) {
        TransferResult out;
        out.start_time_ps = async_enabled() ? ready : origin;
        const auto policy = copy_op(r) ? std::string("copy") : strategy();
        auto count = [&](const char *key) { return unsigned_value(answer.at(key)); };
        const auto tick = count("tick_ps");
        const auto &rank_ticks = answer.at("rank_visible_ticks");
        if (!rank_ticks.is_array() || rank_ticks.as_array().size() != ranks.size() ||
            count("wire_up_bytes") > count("wire_bytes") ||
            count("wire_bytes") - count("wire_up_bytes") != count("wire_down_bytes"))
            throw std::runtime_error("SUE_RESPONSE_ACCOUNTING");
        const auto lookup = count("lookup_ticks"), visible = count("visible_ticks"),
                   drain = count("drain_ticks");
        SimTime last_rank = 0;
        for (const auto &value : rank_ticks.as_array()) {
            if (value.is_null())
                continue;
            last_rank = std::max(last_rank, unsigned_value(value, "SUE_RANK_TYPE"));
        }
        if (last_rank != visible || (async_enabled() && (!end || end > visible)) ||
            lookup != (policy == "prefix_table_v1" ? 2U : 0U) || !visible || visible > drain ||
            drain > (std::numeric_limits<SimTime>::max() - origin) / tick ||
            lookup > (std::numeric_limits<SimTime>::max() - origin) / tick - drain)
            throw std::runtime_error("SUE_INVALID_TIMING");
        out.finish_time_ps = origin + (lookup + (async_enabled() ? end : visible)) * tick;
        if (out.finish_time_ps < out.start_time_ps)
            throw std::runtime_error("SUE_WINDOW_EARLY");
        free_at = origin + (lookup + drain) * tick;
        out.service_delay_ps = out.service_busy_time_ps = out.finish_time_ps - out.start_time_ps;
        out.has_service_busy_time = true;
        out.queue_delay_ps = out.start_time_ps - ready;
        // Representative physical path for the legacy single-path display. Keep all spokes as
        // evidence.
        out.actual_path = {r.src_endpoints.front(), hub, r.src_endpoints.back()};
        for (const auto &rank : ranks) {
            out.link_endpoints[rank + "->" + hub] = {rank, hub};
            out.link_endpoints[hub + "->" + rank] = {hub, rank};
        }
        out.execution_events = {
            {FabricEventKind::ServiceStart, r.phase_id, {}, {}, out.start_time_ps, 0},
            {FabricEventKind::ServiceComplete, r.phase_id, {}, {}, out.finish_time_ps, 0},
            {FabricEventKind::TransferComplete, r.phase_id, {}, {}, out.finish_time_ps, 0}};
        auto &a = out.backend_annotations;
        a["sue_members"] = dump(strings(r.src_endpoints));
        a["sue_path_scope"] = "representative_only";
        a["sue_layout"] = r.collective_type == "moe_tensor" ? "routed_bf16_two_batches"
                          : copy_op(r)                      ? "tilesim_partitioned_copy"
                                                            : "bf16_sum_two_batches_256B_per_rank";
        a["sue_profile"] = config.config_profile;
        a["sue_tick_ps"] = std::to_string(tick);
        a["sue_hardware"] = dump(answer.at("effective_hardware"));
        a["sue_policy"] = policy;
        for (const auto key : {"endpoint_offload", "switch_offload"}) {
            const bool actual = answer.at("stats").as_object().at(key).as_bool();
            // Resolve fixed policies even when the caller used a name rather than flags.
            // Adaptive policies (e.g. prefix_table_v1) report their runtime choice.
            const bool fixed = copy_op(r) || policy == "gpu" || policy == "endpoint" ||
                               policy == "switch" || policy == "hybrid";
            const bool expected =
                !copy_op(r) && (policy == "hybrid" ||
                                (policy == "endpoint" && std::string(key) == "endpoint_offload") ||
                                (policy == "switch" && std::string(key) == "switch_offload"));
            if (fixed && actual != expected)
                throw std::runtime_error("SUE_OFFLOAD_MISMATCH");
            a[std::string("sue_") + key] = actual ? "true" : "false";
        }
        a["sue_drain_ps"] = std::to_string(free_at);
        a["sue_input_bytes_per_rank"] = std::to_string(r.message_bytes);
        for (const char *k : {"source", "evidence_id", "job_id", "key", "binary", "data_sha256"})
            a[std::string("sue_") + k] = answer.at(k).as_string();
        for (const char *k : {"wire_bytes", "wire_up_bytes", "wire_down_bytes", "visible_ticks",
                              "lookup_ticks", "drain_ticks", "prefix_per_batch", "stats"})
            a[std::string("sue_") + k] = dump(answer.at(k));
        a["sue_rank_visible_ticks"] = dump(answer.at("rank_visible_ticks"));
        a["sue_rank_order"] = dump(strings(async_enabled() ? order : r.src_endpoints));
        a["sue_group_index"] = std::to_string(group);
        a["sue_window_origin_ps"] = std::to_string(origin);
        a["sue_group_visible_ticks"] = std::to_string(async_enabled() ? end : visible);
        a["sue_counter_scope"] = async_enabled() ? "joint_window" : "operation";
        if (group != 0) {
            for (const auto key :
                 {"sue_wire_bytes", "sue_wire_up_bytes", "sue_wire_down_bytes", "sue_stats"})
                a.erase(key);
        } else {
            stats.total_bytes += count("wire_bytes");
            const SimTime duration_ps = origin - ready + (lookup + visible) * tick;
            stats.total_runtime_us += static_cast<double>(duration_ps) / 1e6;
        }
        ++stats.transfers_executed;
        stats.total_queue_delay_us += static_cast<double>(out.queue_delay_ps) / 1e6;
        return out;
    }
};
} // namespace
std::unique_ptr<IFabricModule> make_systemc_module() {
    return std::make_unique<SystemCModule>();
}
} // namespace TileSim::Fabric
