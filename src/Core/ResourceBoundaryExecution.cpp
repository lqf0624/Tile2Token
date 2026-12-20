#include "Core/ResourceBoundaryExecution.h"
#include "Core/DenseStateArchive.h"
#include "Core/JsonValue.h"
#include "Core/TextSupport.h"
#include "S6_Fabric/FlowDesFabricModule.h"
#include "Core/Sha256.h"
#include <algorithm>
#include <charconv>
#include <fstream>
#include <set>
#include <sstream>
#include <stdexcept>

namespace TileSim::Core {
namespace {
using B = StableSimulationBoundary;
using O = SimulationEventOrigin;
void require(bool condition, const std::string &message) {
    if (!condition)
        throw std::invalid_argument(message);
}
void checked(const ContractResult &r) {
    if (!r.succeeded())
        throw std::runtime_error(r.errors.front().code + ": " + r.errors.front().message);
}
void fields(const JsonObject &o, std::initializer_list<const char *> allowed) {
    std::set<std::string> names;
    for (auto name : allowed)
        names.insert(name);
    for (const auto &[name, value] : o) {
        (void)value;
        require(names.count(name), "BOUNDARY_UNKNOWN_FIELD: " + name);
    }
}
const JsonValue &member(const JsonObject &o, const char *key) {
    auto it = o.find(key);
    require(it != o.end(), std::string("BOUNDARY_FIELD_REQUIRED: ") + key);
    return it->second;
}
std::string string(const JsonObject &o, const char *key) {
    const auto &v = member(o, key);
    require(v.is_string() && !v.as_string().empty(),
            std::string("BOUNDARY_STRING_REQUIRED: ") + key);
    return v.as_string();
}
std::vector<std::string> strings(const JsonObject &o, const char *key, bool optional = false) {
    const auto it = o.find(key);
    if (it == o.end() && optional)
        return {};
    require(it != o.end() && it->second.is_array(),
            std::string("BOUNDARY_STRING_ARRAY_REQUIRED: ") + key);
    std::vector<std::string> result;
    for (const auto &item : it->second.as_array()) {
        require(item.is_string() && !item.as_string().empty(),
                std::string("BOUNDARY_STRING_ARRAY_REQUIRED: ") + key);
        result.push_back(item.as_string());
    }
    return result;
}
uint64_t integer(const JsonObject &o, const char *key, uint64_t fallback = 0) {
    auto it = o.find(key);
    if (it == o.end())
        return fallback;
    const auto &v = it->second;
    require(v.is_number(), std::string("BOUNDARY_INTEGER_REQUIRED: ") + key);
    const auto &token = v.as_number_token();
    uint64_t n = 0;
    auto r = std::from_chars(token.data(), token.data() + token.size(), n);
    require(r.ec == std::errc{} && r.ptr == token.data() + token.size(),
            std::string("BOUNDARY_INTEGER_REQUIRED: ") + key);
    return n;
}
double positive(const JsonObject &o, const char *key, double fallback) {
    auto it = o.find(key);
    if (it == o.end())
        return fallback;
    require(it->second.is_number() && it->second.as_number() > 0,
            std::string("BOUNDARY_POSITIVE_REQUIRED: ") + key);
    return it->second.as_number();
}
SimulationEventIngressRecord event(const std::string &kind, const std::string &subject,
                                   uint64_t time, B boundary, O origin,
                                   const std::string &cause = {}) {
    SimulationEventIngressRecord r;
    r.boundary = boundary;
    r.origin = origin;
    r.event.header.contract_kind = "simulation_event";
    r.event.event_id = "boundary::" + kind + "::" + subject;
    r.event.header.object_id = r.event.event_id;
    r.event.subject_id = subject;
    r.event.event_kind = kind;
    r.event.event_time_ps = time;
    if (!cause.empty())
        r.event.dependency_event_ids = {cause};
    return r;
}
using Program = ResourceBoundaryProgram;
Program parse(const std::string &text) {
    const auto root = JsonParser(text).parse();
    require(root.is_object(), "BOUNDARY_OBJECT_REQUIRED");
    const auto &o = root.as_object();
    fields(o, {"schema_version", "name", "entry_kind", "initial_state", "start_time_ps",
               "kv_config", "device_profile", "operations", "trace_provenance"});
    require(string(o, "schema_version") == "tilesim.resource_boundary.v1",
            "BOUNDARY_SCHEMA_UNSUPPORTED");
    require(string(o, "initial_state") == "idle", "BOUNDARY_INITIAL_STATE_UNSUPPORTED: use a real "
                                                  "library snapshot to continue physical history");
    const auto &provenance = member(o, "trace_provenance");
    require(provenance.is_object(), "BOUNDARY_PROVENANCE_REQUIRED");
    const auto &prov = provenance.as_object();
    require(string(prov, "source_mode") == "synthetic_trace" &&
                string(prov, "calibration_level") == "uncalibrated" &&
                string(prov, "allowed_claim_scope") == "exploratory",
            "BOUNDARY_SOURCE_SCOPE_UNSUPPORTED");
    string(prov, "source_id");
    string(prov, "generation_path");
    Program p;
    p.name = string(o, "name");
    p.entry = string(o, "entry_kind");
    p.start = integer(o, "start_time_ps");
    require(p.entry == "device" || p.entry == "kv_cache" || p.entry == "collective",
            "BOUNDARY_ENTRY_UNSUPPORTED");
    const auto &kv = member(o, "kv_config");
    require(kv.is_object(), "BOUNDARY_KV_CONFIG_REQUIRED");
    fields(kv.as_object(), {"capacity_bytes", "page_size_bytes"});
    p.kv.capacity_bytes = integer(kv.as_object(), "capacity_bytes");
    p.kv.page_size_bytes = integer(kv.as_object(), "page_size_bytes", 16384);
    require(p.kv.capacity_bytes && p.kv.page_size_bytes, "BOUNDARY_KV_CAPACITY_REQUIRED");
    const auto &dev = member(o, "device_profile");
    require(dev.is_object(), "BOUNDARY_DEVICE_PROFILE_REQUIRED");
    const auto &d = dev.as_object();
    fields(d, {"profile_id", "peak_tflops", "memory_bandwidth_gbps", "copy_bandwidth_gbps",
               "launch_overhead_ps"});
    p.device.profile_id = string(d, "profile_id");
    p.device.peak_tflops = positive(d, "peak_tflops", 100);
    p.device.memory_bandwidth_gbps = positive(d, "memory_bandwidth_gbps", 2000);
    p.device.copy_bandwidth_gbps = positive(d, "copy_bandwidth_gbps", 1000);
    p.device.launch_overhead_ps = integer(d, "launch_overhead_ps", 2000000);
    const auto &ops = member(o, "operations");
    require(ops.is_array() && !ops.as_array().empty() && ops.as_array().size() <= 1024,
            "BOUNDARY_OPERATION_BUDGET");
    std::set<std::string> ids;
    std::map<std::string, uint64_t> counts;
    for (const auto &value : ops.as_array()) {
        require(value.is_object(), "BOUNDARY_OPERATION_REQUIRED");
        const auto &a = value.as_object();
        fields(a, {"fragment_id", "request_id", "call_id", "dependencies", "ready_time_ps",
                   "device", "kv_cache", "collective"});
        FragmentResourceIntent i;
        auto &f = i.fragment;
        f.fragment_id = string(a, "fragment_id");
        f.request_id = string(a, "request_id");
        f.model_execution_call_id = string(a, "call_id");
        f.partition_reference = "declared-resource-boundary";
        f.local_partition_id = f.fragment_id;
        f.modeling_granularity = "operator";
        f.completion_condition = "all_resources_completed";
        f.dependency_fragment_ids = strings(a, "dependencies", true);
        i.event_time_ps = integer(a, "ready_time_ps", p.start);
        require(i.event_time_ps >= p.start && ids.insert(f.fragment_id).second,
                "BOUNDARY_ID_OR_TIME_INVALID");
        ++counts[f.model_execution_call_id];
        if (a.count("device")) {
            require(a.at("device").is_object(), "BOUNDARY_DEVICE_OBJECT_REQUIRED");
            const auto &x = a.at("device").as_object();
            fields(x, {"kind", "operation_kind", "flops", "memory_bytes", "copy_bytes",
                       "placement_id", "stream_id"});
            S4::DeviceResourceTask t;
            t.task_id = f.fragment_id + "::device";
            t.request_id = f.request_id;
            t.fragment_id = f.fragment_id;
            t.model_execution_call_id = f.model_execution_call_id;
            t.operation_kind = string(x, "operation_kind");
            const auto k = string(x, "kind");
            require(k == "compute" || k == "memory" || k == "copy" || k == "compute_and_memory",
                    "BOUNDARY_DEVICE_KIND_INVALID");
            t.kind = k == "memory"               ? S4::DeviceTaskKind::Memory
                     : k == "copy"               ? S4::DeviceTaskKind::Copy
                     : k == "compute_and_memory" ? S4::DeviceTaskKind::ComputeAndMemory
                                                 : S4::DeviceTaskKind::Compute;
            t.flop_count = static_cast<double>(integer(x, "flops"));
            t.memory_bytes = integer(x, "memory_bytes");
            t.copy_bytes = integer(x, "copy_bytes");
            t.placement_id = get_string(x, "placement_id");
            t.stream_id = get_string(x, "stream_id", "default");
            i.device_task = t;
        }
        if (a.count("kv_cache")) {
            require(a.at("kv_cache").is_object(), "BOUNDARY_KV_OBJECT_REQUIRED");
            const auto &x = a.at("kv_cache").as_object();
            fields(x, {"kind", "bytes", "source_pool", "destination_pool", "content_key"});
            Memory::KVCacheOperation k;
            k.operation_id = f.fragment_id + "::kv";
            k.request_id = f.request_id;
            k.fragment_id = f.fragment_id;
            k.model_execution_call_id = f.model_execution_call_id;
            const auto kind = string(x, "kind");
            require(kind == "allocate" || kind == "grow" || kind == "release" ||
                        kind == "migrate" || kind == "remote_read",
                    "BOUNDARY_KV_KIND_INVALID");
            k.kind = kind == "grow"          ? Memory::KVOperationKind::Grow
                     : kind == "release"     ? Memory::KVOperationKind::Release
                     : kind == "migrate"     ? Memory::KVOperationKind::Migrate
                     : kind == "remote_read" ? Memory::KVOperationKind::RemoteRead
                                             : Memory::KVOperationKind::Allocate;
            k.bytes = integer(x, "bytes");
            k.source_pool = get_string(x, "source_pool");
            k.destination_pool = get_string(x, "destination_pool");
            k.content_key = get_string(x, "content_key", f.request_id);
            i.kv_operation = k;
        }
        if (a.count("collective")) {
            require(a.at("collective").is_object(), "BOUNDARY_COLLECTIVE_OBJECT_REQUIRED");
            const auto &x = a.at("collective").as_object();
            fields(x, {"type", "algorithm", "participants", "bytes", "chunk_bytes"});
            Collective::CollectiveOperation c;
            c.collective_id = f.fragment_id + "::collective";
            c.request_id = f.request_id;
            c.fragment_id = f.fragment_id;
            c.model_execution_call_id = f.model_execution_call_id;
            c.collective_type = string(x, "type");
            auto algorithm = string(x, "algorithm");
            require(algorithm == "ring" || algorithm == "tree",
                    "BOUNDARY_COLLECTIVE_ALGORITHM_UNSUPPORTED");
            c.algorithm = algorithm == "ring" ? Collective::CollectiveAlgorithm::Ring
                                              : Collective::CollectiveAlgorithm::Tree;
            c.participants = strings(x, "participants");
            c.message_bytes = integer(x, "bytes");
            c.chunk_bytes = integer(x, "chunk_bytes");
            i.collective_operation = c;
        }
        require(i.device_task.has_value() || i.kv_operation.has_value() ||
                    i.collective_operation.has_value(),
                "BOUNDARY_RESOURCE_REQUIRED");
        p.intents.push_back(i);
    }
    std::map<std::string, const FragmentResourceIntent *> by_id;
    for (auto &i : p.intents) {
        i.expected_fragment_count_for_call = counts.at(i.fragment.model_execution_call_id);
        by_id.emplace(i.fragment.fragment_id, &i);
    }
    for (const auto &i : p.intents) {
        std::set<std::string> unique;
        for (const auto &dep : i.fragment.dependency_fragment_ids) {
            require(by_id.count(dep) && dep != i.fragment.fragment_id && unique.insert(dep).second,
                    "BOUNDARY_DEPENDENCY_INVALID");
            const auto &f = by_id.at(dep)->fragment;
            require(f.request_id == i.fragment.request_id &&
                        f.model_execution_call_id == i.fragment.model_execution_call_id,
                    "BOUNDARY_DEPENDENCY_SCOPE_MISMATCH");
        }
        if (i.fragment.dependency_fragment_ids.empty())
            require((p.entry == "device" && i.device_task) ||
                        (p.entry == "kv_cache" && i.kv_operation) ||
                        (p.entry == "collective" && i.collective_operation),
                    "BOUNDARY_ROOT_ENTRY_MISMATCH");
    }
    std::set<std::string> done;
    while (done.size() < p.intents.size()) {
        auto n = done.size();
        for (const auto &i : p.intents)
            if (std::all_of(i.fragment.dependency_fragment_ids.begin(),
                            i.fragment.dependency_fragment_ids.end(),
                            [&](const auto &id) { return done.count(id); }))
                done.insert(i.fragment.fragment_id);
        require(done.size() != n, "BOUNDARY_DEPENDENCY_CYCLE");
    }
    return p;
}
struct State {
    S7Host owner;
    std::map<std::string, std::shared_ptr<Fabric::FlowDesFabricModule>> modules;
    S7ResourceSemanticReport report;
    std::map<std::string, NetworkDemandRecord> demands;
    std::map<std::string, std::string> demand_fragments;
    std::map<std::string, uint64_t> pending, finishes;
    std::set<std::string> scheduled, completed, done_demands, completed_calls;
    State(const Program &p) : owner(p.kv, p.device) {
        if (!p.initial_kv_state.empty())
            owner.load_resource_kv_state(p.initial_kv_state);
        if (p.kv_read)
            checked(owner.validate_resource_kv_read(p.kv_read->owner, p.kv_read->content,
                                                    p.kv_read->pool, p.kv_read->bytes, p.start));
    }
    State clone() const {
        State copy = *this;
        copy.modules.clear();
        for (const auto &[id, m] : modules)
            copy.modules.emplace(id, m->clone_boundary_state());
        return copy;
    }
};
} // namespace
class ResourceBoundarySnapshot {
  public:
    const State state;
    const DesCheckpoint checkpoint;
    const std::string program_sha, topology_sha;
    const Program program;
    ResourceBoundarySnapshot(State s, DesCheckpoint c, std::string p, std::string t, Program spec)
        : state(std::move(s)), checkpoint(std::move(c)), program_sha(std::move(p)),
          topology_sha(std::move(t)), program(std::move(spec)) {}
};
static ResourceBoundaryExecutionResult
execute_program(const Program &p, const std::string &identity, const std::string &topology_path,
                uint64_t stop_time, const std::shared_ptr<const ResourceBoundarySnapshot> &snapshot,
                bool stop_before_network, bool next_call = false) {
    ResourceBoundaryExecutionResult output;
    output.input_sha256 = identity;
    output.topology_sha256 = Core::sha256_file(topology_path);
    output.entry_kind = p.entry;
    output.start_mode = next_call  ? "completed_call_continuation"
                        : snapshot ? "snapshot_continuation"
                                   : "idle_resources";
    require(!snapshot || ((next_call || snapshot->program_sha == output.input_sha256) &&
                          snapshot->topology_sha == output.topology_sha256),
            "BOUNDARY_SNAPSHOT_IDENTITY_MISMATCH");
    const auto topology = TraceLoader().load_topology_spec(topology_path);
    require(Core::sha256_file(topology_path) == output.topology_sha256, "BOUNDARY_TOPOLOGY_CHANGED");
    State state = snapshot && !next_call ? snapshot->state.clone() : State(p);
    if (next_call) {
        require(snapshot && snapshot->checkpoint.pending_events.empty() &&
                    snapshot->state.completed.size() == snapshot->program.intents.size() &&
                    p.start >= snapshot->checkpoint.logical_time_ps,
                "BOUNDARY_PREVIOUS_CALL_NOT_COMPLETE");
        auto old_device = snapshot->program.device, new_device = p.device;
        auto old_kv = snapshot->program.kv, new_kv = p.kv;
        DenseArchive::Archive a, b;
        a(old_device, old_kv);
        b(new_device, new_kv);
        require(a.bytes == b.bytes, "BOUNDARY_CHAIN_CONFIGURATION_MISMATCH");
        require(snapshot->state.owner.save_resource_kv_state() == p.initial_kv_state,
                "BOUNDARY_CHAIN_KV_STATE_MISMATCH");
        auto previous = snapshot->state.clone();
        state.owner = std::move(previous.owner);
        state.modules = std::move(previous.modules);
    }
    if (!snapshot)
        for (const auto &domain : topology.domains) {
            auto binding =
                std::find_if(topology.module_bindings.begin(), topology.module_bindings.end(),
                             [&](const auto &b) { return b.module_name == domain.module_binding; });
            require(binding != topology.module_bindings.end(), "BOUNDARY_FABRIC_BINDING_MISSING");
            require(binding->module_name == "flow_scale_up_des" ||
                        binding->module_name == "flow_scale_out_des",
                    "BOUNDARY_FABRIC_BACKEND_UNSUPPORTED");
            auto m = std::make_shared<Fabric::FlowDesFabricModule>(binding->module_name,
                                                                   domain.domain_type);
            m->load_domain_spec(domain, *binding, topology);
            std::string reason;
            require(m->validate_domain_spec(reason), "BOUNDARY_FABRIC_INVALID: " + reason);
            require(!m->async_enabled(), "BOUNDARY_ASYNC_FABRIC_STATE_UNSUPPORTED");
            state.modules.emplace(domain.domain_id, m);
        }
    std::map<std::string, const FragmentResourceIntent *> intents;
    for (const auto &i : p.intents)
        intents.emplace(i.fragment.fragment_id, &i);
    auto schedule = [&](DesTransition &t, uint64_t now, const std::string &cause) {
        for (const auto &i : p.intents) {
            const auto &id = i.fragment.fragment_id;
            if (state.scheduled.count(id))
                continue;
            if (!std::all_of(i.fragment.dependency_fragment_ids.begin(),
                             i.fragment.dependency_fragment_ids.end(),
                             [&](const auto &d) { return state.completed.count(d); }))
                continue;
            state.scheduled.insert(id);
            t.emitted_events.push_back(event("submit", id, std::max(now, i.event_time_ps),
                                             B::ResourceOperation, O::ExecutionSemantics, cause));
        }
    };
    auto append = [&](const ResourceSemanticStepResult &step, const std::string &fragment,
                      uint64_t now, const std::string &cause, DesTransition &t) {
        checked(step.result);
        state.report.operations.insert(state.report.operations.end(), step.operations.begin(),
                                       step.operations.end());
        state.report.feedback.insert(state.report.feedback.end(), step.feedback.begin(),
                                     step.feedback.end());
        for (const auto &feedback : step.feedback)
            if (feedback.kind == ResourceFeedbackKind::ModelExecutionCallCompleted)
                t.emitted_events.push_back(event("call_complete", feedback.model_execution_call_id,
                                                 feedback.event_time_ps, B::ModelExecutionCall,
                                                 O::InferenceRuntime, cause));
        uint64_t finish = now;
        for (const auto &op : step.operations)
            finish = std::max(finish, op.completion_time_ps);
        for (const auto &f : step.feedback)
            finish = std::max(finish, f.event_time_ps);
        state.finishes[fragment] = std::max(state.finishes[fragment], finish);
        for (const auto &d : step.network_demands) {
            require(state.demands.emplace(d.contract.demand_id, d).second,
                    "BOUNDARY_DEMAND_DUPLICATE");
            state.report.network_demands.push_back(d);
            state.demand_fragments.emplace(d.contract.demand_id, fragment);
            ++state.pending[fragment];
            t.emitted_events.push_back(event(
                "network_ready", d.contract.demand_id, std::max(now, d.earliest_ready_time_ps),
                B::CommunicationDemand, O::NetworkHardwareResources, cause));
        }
        if (state.pending[fragment] == 0)
            t.emitted_events.push_back(event("fragment_complete", fragment,
                                             state.finishes[fragment], B::ResourceOperation,
                                             O::ExecutionSemantics, cause));
    };
    DesRunConfiguration config;
    config.run_id = "boundary::" + p.name;
    config.configuration_digest = output.input_sha256 + output.topology_sha256;
    config.start_time_ps = snapshot && !next_call ? snapshot->checkpoint.logical_time_ps : p.start;
    config.stop_time_ps = stop_time;
    config.max_committed_events = 200000;
    config.max_same_time_commits = 200000;
    if (stop_before_network)
        config.stop_boundary = B::ResourceOperation;
    auto handler = [&](const SimulationEventIngressRecord &r, uint64_t) {
        DesTransition t;
        const auto &e = r.event;
        const auto now = e.event_time_ps;
        try {
            if (e.event_kind == "bootstrap")
                schedule(t, now, e.event_id);
            else if (e.event_kind == "submit") {
                auto i = *intents.at(e.subject_id);
                i.event_time_ps = now;
                append(state.owner.submit_resource_intent(i), e.subject_id, now, e.event_id, t);
            } else if (e.event_kind == "fragment_complete") {
                require(state.completed.insert(e.subject_id).second,
                        "BOUNDARY_FRAGMENT_COMPLETED_TWICE");
                schedule(t, now, e.event_id);
            } else if (e.event_kind == "call_complete") {
                require(state.completed_calls.insert(e.subject_id).second,
                        "BOUNDARY_CALL_COMPLETED_TWICE");
                if (p.kv_write) {
                    const auto &w = *p.kv_write;
                    require(w.call_id == e.subject_id, "BOUNDARY_KV_WRITE_CALL_MISMATCH");
                    checked(state.owner.commit_resource_kv_write(w.owner, w.content, w.pool,
                                                                 w.bytes, now));
                    ResourceFeedback f;
                    f.kind = ResourceFeedbackKind::DataReady;
                    f.request_id = w.owner;
                    f.fragment_id = w.fragment_id;
                    f.model_execution_call_id = w.call_id;
                    f.subject_id = w.call_id + "::kv_write";
                    f.resource_operation_id = f.subject_id;
                    f.event_time_ps = now;
                    f.reason = "local_model_call_write_completed";
                    checked(normalize_resource_feedback(f));
                    state.report.feedback.push_back(f);
                    t.emitted_events.push_back(event("kv_write_committed", w.call_id, now,
                                                     B::ResourceOperation, O::KvCacheModel,
                                                     e.event_id));
                }
            } else if (e.event_kind == "kv_write_committed") {
            } else if (e.event_kind == "network_ready") {
                const auto &d = state.demands.at(e.subject_id);
                const auto &source = d.contract.source_endpoint;
                const auto &destination = d.contract.destination_endpoint;
                const auto device_group = [&](const auto &endpoint) {
                    const auto device = std::find_if(topology.devices.begin(), topology.devices.end(),
                        [&](const auto &item) { return item.device_id == endpoint; });
                    return device == topology.devices.end() ? std::string{} : device->group_id;
                };
                const auto source_group = device_group(source);
                const auto preferred = !source_group.empty() && source_group == device_group(destination)
                    ? Fabric::FabricDomainKind::ScaleUp : Fabric::FabricDomainKind::ScaleOut;
                const auto contains = [&](const auto &a) {
                    return std::find(a.member_devices.begin(), a.member_devices.end(), source) != a.member_devices.end() &&
                           std::find(a.member_devices.begin(), a.member_devices.end(), destination) != a.member_devices.end();
                };
                auto domain = std::find_if(topology.domains.begin(), topology.domains.end(),
                    [&](const auto &a) { return a.domain_type == preferred && contains(a); });
                if (domain == topology.domains.end())
                    domain = std::find_if(topology.domains.begin(), topology.domains.end(), contains);
                require(domain != topology.domains.end(), "BOUNDARY_NETWORK_ENDPOINTS_UNRESOLVED");
                Fabric::TransferRequest request;
                request.request_id = d.data_request_id.empty() ? d.contract.resource_operation_id
                                                               : d.data_request_id;
                request.phase_id = d.contract.demand_id;
                request.collective_id = d.contract.resource_operation_id;
                request.collective_type = d.collective_type;
                request.collective_role = d.source_module;
                request.algorithm_hint = d.algorithm_hint;
                request.src_endpoints = {source};
                request.dst_endpoints = {destination};
                request.message_bytes = d.contract.bytes;
                request.participant_count = 2;
                request.collective_rounds = d.collective_rounds;
                Fabric::ExecutionContext context;
                context.logical_time_ps = now;
                context.request_id = request.request_id;
                const auto m = state.modules.at(domain->domain_id);
                const auto transfer = m->execute_transfer(request, context);
                require(!Fabric::is_fatal_transfer_failure(transfer.fallback_reason) &&
                            transfer.finish_time_ps >= now,
                        "BOUNDARY_NETWORK_FAILED: " + transfer.fallback_reason);
                Fabric::ExecutionRecord record;
                record.request_id = request.request_id;
                record.phase_id = request.phase_id;
                record.collective_id = request.collective_id;
                record.module_id = m->module_id();
                record.domain_id = domain->domain_id;
                record.module_kind = Fabric::to_string(m->module_kind());
                record.fidelity_level = "des";
                record.start_time_ps = transfer.start_time_ps;
                record.finish_time_ps = transfer.finish_time_ps;
                record.release_time_ps = now;
                record.queue_delay_ps = transfer.queue_delay_ps;
                record.serialization_delay_ps = transfer.serialization_delay_ps;
                record.service_busy_time_ps = transfer.service_busy_time_ps;
                record.has_service_busy_time = transfer.has_service_busy_time;
                record.actual_path = transfer.actual_path;
                record.execution_events = transfer.execution_events;
                record.resource_annotations["bytes"] = std::to_string(d.contract.bytes);
                record.resource_annotations["fragment_id"] =
                    state.demand_fragments.at(d.contract.demand_id);
                state.report.fabric_timeline.push_back(record);
                t.emitted_events.push_back(event("network_complete", e.subject_id,
                                                 transfer.finish_time_ps, B::CommunicationDemand,
                                                 O::NetworkHardwareResources, e.event_id));
            } else if (e.event_kind == "network_complete") {
                require(state.done_demands.insert(e.subject_id).second,
                        "BOUNDARY_NETWORK_COMPLETED_TWICE");
                const auto &d = state.demands.at(e.subject_id);
                auto &pending = state.pending[state.demand_fragments.at(d.contract.demand_id)];
                require(pending > 0, "BOUNDARY_PENDING_UNDERFLOW");
                --pending;
                append(state.owner.complete_resource_network_demand(e.subject_id, now),
                       state.demand_fragments.at(d.contract.demand_id), now, e.event_id, t);
            } else
                throw std::runtime_error("BOUNDARY_EVENT_UNKNOWN");
        } catch (const std::exception &error) {
            t.result =
                contract_fail_closed(ErrorCategory::ContractViolation, "BOUNDARY_EXECUTION_FAILED",
                                     error.what(), e.subject_id);
            t.failure_kind = DesFailureKind::ModelStall;
        }
        return t;
    };
    if (snapshot && !next_call)
        output.des = DeterministicDesKernel().resume(config, snapshot->checkpoint, handler);
    else {
        SimulationEventIngressBatch initial;
        initial.records = {
            event("bootstrap", p.name, p.start, B::ResourceOperation, O::ExecutionSemantics)};
        output.des = DeterministicDesKernel().run(config, initial, handler);
    }
    checked(output.des.result);
    require(output.des.completed() || output.des.termination == DesTermination::BoundaryReached,
            "BOUNDARY_DES_INCOMPLETE");
    if (output.des.completed())
        require(state.completed.size() == p.intents.size() &&
                    state.done_demands.size() == state.demands.size(),
                "BOUNDARY_COMPLETION_INCOMPLETE");
    state.report.invariant_report = state.owner.check_resource_invariants();
    checked(state.report.invariant_report.result);
    state.report.result = contract_success();
    state.report.scheduling_path = "declared_resource_boundary_global_des_v1";
    state.report.completion_time_ps = output.des.logical_time_ps;
    state.report.des_termination = to_string(output.des.termination);
    state.report.des_committed_events = output.des.committed_events;
    state.report.des_committed_event_count = output.des.committed_events.size();
    state.report.des_committed_event_digest = output.des.committed_event_digest;
    for (const auto &[id, m] : state.modules)
        state.report.fabric_module_stats[id] = m->collect_stats();

    std::ostringstream physical;
    physical << "{\"resources\":" << state.owner.resource_boundary_state_json() << ",\"fabric\":{";
    bool first_module = true;
    for (const auto &[id, m] : state.modules) {
        if (!first_module)
            physical << ',';
        first_module = false;
        physical << '\"' << escape_json_string(id) << "\":" << m->reservation_boundary_state_json();
    }
    physical << "}}";
    output.physical_state_json = physical.str();
    output.resources = state.report;
    output.kv_owner_state = state.owner.save_resource_kv_state();
    output.snapshot = std::make_shared<ResourceBoundarySnapshot>(
        state.clone(), output.des.checkpoint, output.input_sha256, output.topology_sha256, p);
    return output;
}
void validate_resource_boundary_program(const ResourceBoundaryProgram &p,
                                        const Fabric::TopologySpec &topology) {
    require(!p.name.empty() && !p.intents.empty() && p.intents.size() <= 1024,
            "BOUNDARY_OPERATION_BUDGET");
    std::set<std::string> devices;
    for (const auto &d : topology.devices)
        devices.insert(d.device_id);
    std::map<std::string, const FragmentResourceIntent *> ids;
    std::map<std::string, uint64_t> counts;
    for (const auto &i : p.intents) {
        const auto &f = i.fragment;
        require(!f.fragment_id.empty() && !f.request_id.empty() &&
                    !f.model_execution_call_id.empty() && ids.emplace(f.fragment_id, &i).second,
                "BOUNDARY_FRAGMENT_ID_DUPLICATE_OR_EMPTY");
        require(i.event_time_ps >= p.start && i.buffer_outputs.empty() &&
                    i.scheduling_dependency_fragment_ids.empty(),
                "BOUNDARY_UNSUPPORTED_FRAGMENT_STATE");
        require(i.device_task || i.kv_operation || i.collective_operation,
                "BOUNDARY_RESOURCE_REQUIRED");
        ++counts[f.model_execution_call_id];
        if (i.device_task) {
            const auto &t = *i.device_task;
            require(devices.count(t.placement_id) && t.fragment_id == f.fragment_id &&
                        t.request_id == f.request_id &&
                        t.model_execution_call_id == f.model_execution_call_id && !t.kernel_launch,
                    "BOUNDARY_DEVICE_PLACEMENT_OR_IDENTITY_INVALID");
        }
        if (i.kv_operation) {
            const auto &k = *i.kv_operation;
            require(k.fragment_id == f.fragment_id && k.request_id == f.request_id &&
                        k.model_execution_call_id == f.model_execution_call_id,
                    "BOUNDARY_KV_IDENTITY_INVALID");
        }
        if (i.collective_operation) {
            const auto &c = *i.collective_operation;
            std::set<std::string> unique;
            require(c.fragment_id == f.fragment_id && c.request_id == f.request_id &&
                        c.model_execution_call_id == f.model_execution_call_id,
                    "BOUNDARY_COLLECTIVE_IDENTITY_INVALID");
            for (const auto &id : c.participants)
                require(devices.count(id) && unique.insert(id).second,
                        "BOUNDARY_COLLECTIVE_PLACEMENT_INVALID");
        }
    }
    for (const auto *range : {&p.kv_read, &p.kv_write})
        if (*range) {
            const auto &r = **range;
            require(!r.owner.empty() && !r.content.empty() && !r.pool.empty() && r.bytes &&
                        counts.count(r.call_id),
                    "BOUNDARY_KV_RANGE_INVALID");
            require(range != &p.kv_write || !r.fragment_id.empty(),
                    "BOUNDARY_KV_WRITE_FRAGMENT_REQUIRED");
            if (!r.fragment_id.empty())
                require(ids.count(r.fragment_id) &&
                            ids.at(r.fragment_id)->fragment.request_id == r.owner &&
                            ids.at(r.fragment_id)->fragment.model_execution_call_id == r.call_id,
                        "BOUNDARY_KV_WRITE_DEPENDENCY_INVALID");
        }
    for (const auto &i : p.intents) {
        require(i.expected_fragment_count_for_call == counts.at(i.fragment.model_execution_call_id),
                "BOUNDARY_FRAGMENT_COUNT_INVALID");
        std::set<std::string> unique;
        for (const auto &dep : i.fragment.dependency_fragment_ids) {
            require(ids.count(dep) && dep != i.fragment.fragment_id && unique.insert(dep).second,
                    "BOUNDARY_DEPENDENCY_INVALID");
            const auto &f = ids.at(dep)->fragment;
            require(f.model_execution_call_id == i.fragment.model_execution_call_id &&
                        f.request_id == i.fragment.request_id,
                    "BOUNDARY_DEPENDENCY_SCOPE_MISMATCH");
        }
    }
    std::set<std::string> done;
    while (done.size() < ids.size()) {
        const auto prior = done.size();
        for (const auto &i : p.intents)
            if (std::all_of(i.fragment.dependency_fragment_ids.begin(),
                            i.fragment.dependency_fragment_ids.end(),
                            [&](const auto &id) { return done.count(id); }))
                done.insert(i.fragment.fragment_id);
        require(done.size() > prior, "BOUNDARY_DEPENDENCY_CYCLE");
    }
}
ResourceBoundaryExecutionResult execute_resource_boundary(
    const std::string &text, const std::string &topology_path, uint64_t stop_time,
    const std::shared_ptr<const ResourceBoundarySnapshot> &snapshot, bool stop_before_network) {
    return execute_program(parse(text), Core::sha256_content(text), topology_path, stop_time,
                           snapshot, stop_before_network);
}
ResourceBoundaryExecutionResult
execute_resource_boundary(const ResourceBoundaryProgram &program, const std::string &topology_path,
                          const std::shared_ptr<const ResourceBoundarySnapshot> &previous) {
    validate_resource_boundary_program(program, TraceLoader().load_topology_spec(topology_path));
    auto copy = program;
    DenseArchive::Archive archive;
    archive(copy);
    return execute_program(program, Core::sha256_content(archive.bytes), topology_path, UINT64_MAX,
                           previous, false, static_cast<bool>(previous));
}
std::string to_json(const ResourceBoundaryExecutionResult &r) {
    auto quote = [](const auto &s) { return "\"" + escape_json_string(s) + "\""; };
    uint64_t emitted = 0;
    for (const auto &d : r.resources.network_demands) {
        require(d.contract.bytes <= UINT64_MAX - emitted, "BOUNDARY_BYTE_OVERFLOW");
        emitted += d.contract.bytes;
    }
    std::ostringstream o;
    o << "{\"schema_version\":\"tilesim.resource_boundary.result.v1\",\"entry_kind\":"
      << quote(r.entry_kind) << ",\"start_mode\":" << quote(r.start_mode)
      << ",\"input_sha256\":" << quote(r.input_sha256)
      << ",\"topology_sha256\":" << quote(r.topology_sha256)
      << ",\"termination\":" << quote(to_string(r.des.termination))
      << ",\"logical_time_ps\":" << r.des.logical_time_ps
      << ",\"claim_scope\":\"synthetic_boundary_execution; no request metrics or real fidelity "
         "claim\",\"snapshot_scope\":\"exact in-process resource owners and reservation Flow DES; "
         "no Dense/credit/async/durable restore\",\"resource_live_bytes\":"
      << r.resources.invariant_report.live_bytes << ",\"emitted_network_bytes\":" << emitted
      << ",\"physical_state\":" << r.physical_state_json
      << ",\"owner_invariant_network_bytes\":" << r.resources.invariant_report.emitted_network_bytes
      << ",\"events\":[";
    bool first = true;
    for (const auto &x : r.des.committed_events) {
        if (!first)
            o << ',';
        first = false;
        const auto &e = x.event;
        o << "{\"id\":" << quote(e.event_id) << ",\"subject\":" << quote(e.subject_id)
          << ",\"kind\":" << quote(e.event_kind) << ",\"time_ps\":" << e.event_time_ps
          << ",\"dependencies\":[";
        bool f = true;
        for (const auto &d : e.dependency_event_ids) {
            if (!f)
                o << ',';
            f = false;
            o << quote(d);
        }
        o << "]}";
    }
    o << "],\"pending_events\":[";
    first = true;
    for (const auto &x : r.des.checkpoint.pending_events) {
        if (!first)
            o << ',';
        first = false;
        o << "{\"id\":" << quote(x.event.event_id) << ",\"kind\":" << quote(x.event.event_kind)
          << ",\"time_ps\":" << x.event.event_time_ps << "}";
    }
    o << "],\"operations\":[";
    first = true;
    for (const auto &x : r.resources.operations) {
        if (!first)
            o << ',';
        first = false;
        o << "{\"id\":" << quote(x.contract.operation_id)
          << ",\"fragment\":" << quote(x.contract.fragment_id)
          << ",\"kind\":" << quote(x.operation_kind) << ",\"state\":" << quote(x.state)
          << ",\"bytes\":" << x.contract.bytes << ",\"start_ps\":" << x.start_time_ps
          << ",\"finish_ps\":" << x.completion_time_ps << "}";
    }
    o << "],\"network\":[";
    first = true;
    for (const auto &x : r.resources.fabric_timeline) {
        if (!first)
            o << ',';
        first = false;
        o << "{\"id\":" << quote(x.phase_id) << ",\"domain\":" << quote(x.domain_id)
          << ",\"start_ps\":" << x.start_time_ps << ",\"finish_ps\":" << x.finish_time_ps
          << ",\"completion_committed\":"
          << (std::any_of(r.des.committed_events.begin(), r.des.committed_events.end(),
                          [&](const auto &e) {
                              return e.event.event_kind == "network_complete" &&
                                     e.event.subject_id == x.phase_id;
                          })
                  ? "true"
                  : "false")
          << ",\"queue_ps\":" << x.queue_delay_ps
          << ",\"bytes\":" << quote(x.resource_annotations.at("bytes")) << "}";
    }
    o << "],\"feedback\":[";
    first = true;
    for (const auto &f : r.resources.feedback) {
        if (!first)
            o << ',';
        first = false;
        o << "{\"kind\":" << quote(to_string(f.kind)) << ",\"fragment\":" << quote(f.fragment_id)
          << ",\"call\":" << quote(f.model_execution_call_id) << ",\"time_ps\":" << f.event_time_ps
          << "}";
    }
    o << "]}";
    return o.str();
}
} // namespace TileSim::Core
