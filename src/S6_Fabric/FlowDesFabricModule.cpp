#include "Core/TimeIntervals.h"
#include "S6_Fabric/FlowDesFabricModule.h"

#include "S5_Collective/CollectiveStateMachine.h"
#include "Core/TextSupport.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <deque>
#include <map>
#include <limits>
#include <queue>
#include <set>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace TileSim {
namespace Fabric {
namespace {

SimTime checked_network_add(SimTime a, SimTime b) {
    if(b>std::numeric_limits<SimTime>::max()-a)throw std::runtime_error("NETWORK_PROFILE_TIMELINE_OVERFLOW");
    return a+b;
}

double parameter(const ModuleBindingSpec &binding, const std::string &name, const double fallback,
                 std::string &error) {
    const auto value = binding.override_params.find(name);
    if (value == binding.override_params.end())
        return fallback;
    try {
        size_t consumed = 0;
        const double parsed = std::stod(value->second, &consumed);
        if (consumed != value->second.size() || !std::isfinite(parsed)) {
            error = name + " must be a finite number";
            return fallback;
        }
        return parsed;
    } catch (const std::exception &) {
        error = name + " must be numeric";
        return fallback;
    }
}

SimTime serialization_time(const size_t bytes, const double bandwidth_gbps) {
    if (bandwidth_gbps <= 0.0)
        return 0;
    return std::max<SimTime>(
        1, static_cast<SimTime>(std::ceil(static_cast<double>(bytes) * 8000.0 / bandwidth_gbps)));
}


FabricExecutionEvent event(const FabricEventKind kind, const TransferRequest &request,
                           const std::string &link_id, const SimTime time_ps,
                           const size_t attempt) {
    FabricExecutionEvent emitted;
    emitted.kind = kind;
    emitted.phase_id = request.phase_id;
    emitted.link_id = link_id;
    emitted.port_id = link_id.empty() ? std::string{} : link_id + "::egress";
    emitted.time_ps = time_ps;
    emitted.attempt = attempt;
    return emitted;
}

struct LogicalFlow {
    std::string source;
    std::string destination;
    size_t bytes = 0;
    size_t round = 0;
};

std::string normalized_collective_type(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](const unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return value;
}

std::vector<LogicalFlow> expand_tree_phase(const TransferRequest &request,
                                           const std::string &collective_type) {
    std::vector<LogicalFlow> flows;
    const auto &participants = request.src_endpoints;
    size_t round = 0;
    if (collective_type == "reduce") {
        for (size_t stride = 1; stride < participants.size(); stride *= 2, ++round) {
            for (size_t base = 0; base < participants.size(); base += 2 * stride) {
                if (base + stride >= participants.size())
                    continue;
                flows.push_back({participants[base + stride], participants[base],
                                 request.message_bytes, round});
            }
        }
        return flows;
    }
    for (size_t stride = 1; stride < participants.size(); stride *= 2, ++round) {
        for (size_t source = 0; source < stride && source + stride < participants.size();
             ++source) {
            flows.push_back({participants[source], participants[source + stride],
                             request.message_bytes, round});
        }
    }
    return flows;
}

Collective::CollectiveAlgorithm compatible_algorithm(const std::string &algorithm,
                                                     const std::string &collective_type) {
    if (algorithm == "hierarchical" &&
        (collective_type == "allreduce" || collective_type == "allgather" ||
         collective_type == "alltoall")) {
        return Collective::CollectiveAlgorithm::Hierarchical;
    }
    if (algorithm == "tree" && (collective_type == "allreduce" || collective_type == "allgather")) {
        return Collective::CollectiveAlgorithm::Tree;
    }
    return Collective::CollectiveAlgorithm::Ring;
}

std::vector<LogicalFlow> expand_logical_flows(const TransferRequest &request) {
    std::vector<LogicalFlow> flows;
    if (request.src_endpoints.empty() || request.dst_endpoints.empty())
        return flows;

    const bool shared_participants =
        request.src_endpoints == request.dst_endpoints && request.src_endpoints.size() > 1;
    if (shared_participants && !request.collective_type.empty()) {
        const std::string collective_type = normalized_collective_type(request.collective_type);
        if (collective_type == "reduce" || collective_type == "broadcast")
            return expand_tree_phase(request, collective_type);

        Collective::CollectiveOperation operation;
        operation.collective_id =
            request.collective_id.empty() ? request.phase_id : request.collective_id;
        operation.request_id = request.request_id;
        operation.fragment_id = request.phase_id;
        operation.model_execution_call_id = operation.collective_id;
        operation.collective_type = collective_type;
        operation.participants = request.src_endpoints;
        operation.message_bytes = request.message_bytes;
        operation.chunk_bytes = request.message_bytes;
        operation.algorithm = compatible_algorithm(request.algorithm_hint, collective_type);
        operation.participant_groups = request.participant_groups;

        Collective::CollectiveStateMachine semantics;
        const auto submitted = semantics.submit(operation);
        const auto plan = semantics.plans().find(operation.collective_id);
        if (submitted.succeeded() && plan != semantics.plans().end()) {
            flows.reserve(plan->second.size());
            for (const auto &step : plan->second) {
                flows.push_back({step.source_endpoint, step.destination_endpoint,
                                 static_cast<size_t>(step.bytes), static_cast<size_t>(step.round)});
            }
            return flows;
        }
        return flows;
    }

    // A resource-semantic demand already represents one concrete source to
    // destination step.  Its collective_rounds value is retained as profile
    // matching metadata, but must not duplicate the same physical path when
    // the request carries singleton endpoints.  Full collective requests
    // still expand one logical flow per participant and round below.
    const size_t rounds = request.src_endpoints.size() == 1 && request.dst_endpoints.size() == 1
                              ? 1
                              : std::max<size_t>(1, request.collective_rounds);
    for (size_t round = 0; round < rounds; ++round) {
        for (size_t index = 0; index < request.src_endpoints.size(); ++index) {
            const auto &source = request.src_endpoints[index];
            const auto &destination =
                request.dst_endpoints[(index + round) % request.dst_endpoints.size()];
            flows.push_back({source, destination, request.message_bytes, round});
        }
    }
    return flows;
}

} // namespace

FlowDesFabricModule::FlowDesFabricModule(std::string module_id, const FabricDomainKind kind)
    : module_id_(std::move(module_id)), kind_(kind) {
    stats_.module_id = module_id_;
    stats_.module_kind = to_string(kind_);
    stats_.fidelity_level = to_string(FidelityLevel::DES);
}

std::string FlowDesFabricModule::module_id() const {
    return module_id_;
}
FabricDomainKind FlowDesFabricModule::module_kind() const {
    return kind_;
}
FidelityLevel FlowDesFabricModule::fidelity_level() const {
    return FidelityLevel::DES;
}

void FlowDesFabricModule::load_domain_spec(const DomainSpec &domain,
                                           const ModuleBindingSpec &binding,
                                           const TopologySpec &topology) {
    domain_ = domain;
    binding_ = binding;
    links_.clear();
    port_available_ps_.clear();
    configuration_error_.clear();
    profile_decoder_.reset();
    if (binding.override_params.count("profile_id")) {
        const auto selection = binding.override_params.find("profile_selection");
        const auto scope = binding.override_params.find("profile_timing_scope");
        if (selection != binding.override_params.end() && selection->second != "portable_fallback" &&
            (scope == binding.override_params.end() || scope->second != "single_hop_transfer"))
            configuration_error_ = "NETWORK_PROFILE_TIMING_SCOPE_REQUIRED";
        profile_decoder_ = std::make_unique<GenericFabricModule>(module_id_ + "::profile", kind_, FidelityLevel::DES);
        profile_decoder_->load_domain_spec(domain, binding, topology);
        std::string reason;
        if (!profile_decoder_->validate_domain_spec(reason)) configuration_error_ = reason;
        for (const auto& key : {"profile_queueing_ps", "profile_backpressure_ps"})
            if (parameter(binding, key, 0, configuration_error_) != 0)
                configuration_error_ = "NETWORK_PROFILE_OBSERVED_WAIT_UNSUPPORTED";
    }

    default_bandwidth_gbps_ =
        parameter(binding, "bandwidth_gbps", kind_ == FabricDomainKind::ScaleUp ? 450.0 : 200.0,
                  configuration_error_);
    const double default_latency_us =
        parameter(binding, "latency_us", kind_ == FabricDomainKind::ScaleUp ? 0.8 : 5.0,
                  configuration_error_);
    const double loss_every_n =
        parameter(binding, "loss_every_n_transfers", 0.0, configuration_error_);
    const double max_retransmissions =
        parameter(binding, "max_retransmissions", 1.0, configuration_error_);
    if (default_bandwidth_gbps_ <= 0.0 || default_latency_us < 0.0 || loss_every_n < 0.0 ||
        max_retransmissions < 0.0) {
        configuration_error_ = "fabric timing and reliability parameters are out of range";
    }
    default_latency_ps_ = static_cast<SimTime>(std::max(0.0, default_latency_us) * 1e6);
    loss_every_n_transfers_ = static_cast<size_t>(std::max(0.0, loss_every_n));
    max_retransmissions_ = static_cast<size_t>(std::max(0.0, max_retransmissions));

    const double random_ppm = parameter(binding, "random_loss_ppm", 0.0, configuration_error_);
    const double random_seed = parameter(binding, "random_seed", 1.0, configuration_error_);
    if (random_ppm < 0 || random_ppm > 1000000 || std::floor(random_ppm) != random_ppm ||
        random_seed < 1 || random_seed > 9007199254740991.0 || std::floor(random_seed) != random_seed ||
        (random_ppm > 0 && loss_every_n_transfers_ != 0)) {
        configuration_error_ = "seeded loss requires integer ppm/seed and excludes periodic loss";
    } else {
        random_loss_ppm_ = static_cast<uint64_t>(random_ppm);
        random_state_ = static_cast<uint64_t>(random_seed);
    }

    const auto is_domain_member = [&](const std::string &device) {
        return std::find(domain.member_devices.begin(), domain.member_devices.end(), device) !=
               domain.member_devices.end();
    };
    size_t sequence = 0;
    for (const auto &link : topology.links) {
        if ((!link.domain_id.empty() && link.domain_id != domain.domain_id) ||
            !is_domain_member(link.src_device) || !is_domain_member(link.dst_device))
            continue;
        if (link.bandwidth_gbps < 0.0 || link.latency_us < 0.0) {
            configuration_error_ = "topology link timing parameters cannot be negative";
            continue;
        }
        const double bandwidth =
            link.bandwidth_gbps > 0.0 ? link.bandwidth_gbps : default_bandwidth_gbps_;
        const SimTime latency = link.latency_us > 0.0 ? static_cast<SimTime>(link.latency_us * 1e6)
                                                      : default_latency_ps_;
        const std::string base = domain.domain_id + "::link" + std::to_string(sequence++);
        links_.push_back(
            {base + "::forward", link.link_id, link.src_device, link.dst_device, bandwidth, latency});
        links_.push_back(
            {base + "::reverse", link.link_id, link.dst_device, link.src_device, bandwidth, latency});
    }
    shared_service_.reset(); async_transfers_.clear(); pressured_.clear();
    capacity_changes_.clear(); background_arrivals_.clear(); async_boundaries_.clear();
    async_completed_ = 0; async_bytes_ = 0;
    endpoint_enabled_ = false;
    endpoint_profiles_.clear();
    endpoint_rules_.clear();
    endpoint_transfers_.clear();
    endpoint_submitted_.clear();
    endpoint_time_ps_ = 0;
    endpoint_wake_ps_.reset();
    endpoint_epoch_ = 0;
    const auto mode = binding.override_params.find("service_mode");
    service_mode_ = mode == binding.override_params.end() ? "legacy_reserved" : mode->second;
    if (service_mode_ != "endpoint_des") {
        for (const auto &[key, value] : binding.override_params)
            if (key.rfind("endpoint_rule.", 0) == 0)
                configuration_error_ = "ENDPOINT_RULE_REQUIRES_ENDPOINT_DES";
    }
    if (service_mode_ == "endpoint_des") {
        configure_endpoint_service();
    } else if (service_mode_ != "legacy_reserved") {
        if (service_mode_ != "full_des" && service_mode_ != "adaptive")
            configuration_error_ = "SHARED_LINK_SERVICE_MODE_INVALID";
        if (profile_decoder_ || loss_every_n_transfers_ || random_loss_ppm_)
            configuration_error_ = "SHARED_LINK_PROFILE_OR_RELIABILITY_NOT_SUPPORTED";
        const auto rate = parameter(binding, "shared_capacity_gbps", default_bandwidth_gbps_, configuration_error_);
        const auto quantum = parameter(binding, "service_quantum_ps", 1000, configuration_error_);
        if (rate < 1 || rate > 1000000 || std::floor(rate) != rate || quantum < 1 ||
            quantum > 1000000000 || std::floor(quantum) != quantum)
            configuration_error_ = "SHARED_LINK_RATE_OR_QUANTUM_INVALID";
        const auto physical_limit = links_.empty() ? 0.0 : std::min_element(links_.begin(),links_.end(),
            [](const auto &a,const auto &b) { return a.bandwidth_gbps<b.bandwidth_gbps; })->bandwidth_gbps;
        if (rate>physical_limit) configuration_error_="SHARED_LINK_CAPACITY_EXCEEDS_PATH_LIMIT";
        const auto parse_schedule = [&](const std::string &key, auto &output) {
            const auto parameter = binding.override_params.find(key);
            if (parameter == binding.override_params.end()) return;
            std::istringstream input(parameter->second); std::string item;
            while (std::getline(input, item, ',')) {
                const auto colon = item.find(':');
                if (colon == std::string::npos || item.empty()) throw std::invalid_argument("SHARED_LINK_SCHEDULE_INVALID");
                const auto number = [](const std::string &value) {
                    if (value.empty() || value.find_first_not_of("0123456789") != std::string::npos)
                        throw std::invalid_argument("SHARED_LINK_SCHEDULE_INVALID");
                    return std::stoull(value);
                };
                const auto offset = number(item.substr(0,colon)), value = number(item.substr(colon+1));
                if (!value || (key == "capacity_changes_after_first_submit_ps" &&
                               (value > 1000000 || value > physical_limit)))
                    throw std::invalid_argument("SHARED_LINK_SCHEDULE_INVALID");
                output.emplace_back(offset,value);
            }
            std::sort(output.begin(), output.end());
        };
        try {
            parse_schedule("capacity_changes_after_first_submit_ps", capacity_changes_);
            parse_schedule("background_bytes_after_first_submit_ps", background_arrivals_);
            if (configuration_error_.empty()) {
                initial_shared_capacity_ = static_cast<uint64_t>(rate);
                shared_service_ = std::make_unique<Core::SharedLinkService>(initial_shared_capacity_,
                    service_mode_ == "adaptive", static_cast<uint64_t>(quantum));
            }
        } catch (const std::exception &error) { configuration_error_ = error.what(); }
    }
    std::sort(links_.begin(), links_.end(), [](const DirectedLink &lhs, const DirectedLink &rhs) {
        if (lhs.source != rhs.source)
            return lhs.source < rhs.source;
        if (lhs.destination != rhs.destination)
            return lhs.destination < rhs.destination;
        return lhs.id < rhs.id;
    });
}

bool FlowDesFabricModule::validate_domain_spec(std::string &reason) const {
    if (!configuration_error_.empty()) {
        reason = configuration_error_;
        return false;
    }
    if (domain_.domain_id.empty() || domain_.domain_type != kind_) {
        reason = "domain identity or kind does not match Flow DES module";
        return false;
    }
    if (domain_.member_devices.size() < 2 || links_.empty()) {
        reason = "Flow DES domain requires at least two connected devices";
        return false;
    }
    if (default_bandwidth_gbps_ <= 0.0) {
        reason = "bandwidth_gbps must be positive";
        return false;
    }
    reason.clear();
    return true;
}

FabricCapabilities FlowDesFabricModule::capabilities() const {
    return {{"mesh", "switch", "hierarchical", "leaf_spine", "fat_tree"},
            {"store_and_forward", "credit_based"},
            {"deterministic_loss", "bounded_retransmission", "congestion_stall"}};
}

std::vector<FlowDesFabricModule::DirectedLink>
FlowDesFabricModule::path(const std::string &source, const std::string &destination) const {
    if (source == destination)
        return {};
    std::queue<std::string> frontier;
    std::set<std::string> visited{source};
    std::map<std::string, DirectedLink> predecessor;
    frontier.push(source);
    while (!frontier.empty()) {
        const std::string current = frontier.front();
        frontier.pop();
        for (const auto &link : links_) {
            if (link.source != current || visited.count(link.destination) != 0)
                continue;
            predecessor.emplace(link.destination, link);
            if (link.destination == destination) {
                std::vector<DirectedLink> result;
                std::string cursor = destination;
                while (cursor != source) {
                    const auto found = predecessor.find(cursor);
                    if (found == predecessor.end())
                        return {};
                    result.push_back(found->second);
                    cursor = found->second.source;
                }
                std::reverse(result.begin(), result.end());
                return result;
            }
            visited.insert(link.destination);
            frontier.push(link.destination);
        }
    }
    return {};
}

TransferPlan FlowDesFabricModule::plan_transfer(const TransferRequest &request) {
    TransferPlan plan;
    plan.plan_id = request.phase_id + "::flow_des_plan";
    plan.domain_id = domain_.domain_id;
    plan.module_binding = binding_.module_name;
    if (profile_decoder_) {
        const auto reason = preflight_transfer(request);
        if (!reason.empty()) throw std::runtime_error(reason);
        auto decoder = *profile_decoder_;
        const auto profile = decoder.execute_transfer(request, ExecutionContext{});
        if (profile.fallback_reason.empty() && profile.profile_selection != "portable_fallback") {
            plan.estimated_duration_ps = profile.finish_time_ps - profile.start_time_ps;
            return plan;
        }
    }
    const auto flows = expand_logical_flows(request);
    SimTime round_duration = 0;
    size_t active_round = 0;
    for (const auto &flow : flows) {
        if (flow.round != active_round) {
            plan.estimated_duration_ps = checked_network_add(plan.estimated_duration_ps, round_duration);
            round_duration = 0;
            active_round = flow.round;
        }
        SimTime flow_duration = 0;
        for (const auto &link : path(flow.source, flow.destination)) {
            flow_duration = checked_network_add(flow_duration, checked_network_add(link.latency_ps, serialization_time(flow.bytes, link.bandwidth_gbps)));
        }
        round_duration = std::max(round_duration, flow_duration);
    }
    plan.estimated_duration_ps = checked_network_add(plan.estimated_duration_ps, round_duration);
    return plan;
}

std::string FlowDesFabricModule::preflight_transfer(const TransferRequest &request) const {
    const auto flows = expand_logical_flows(request);
    if (profile_decoder_) {
        // Reuse the selected-binding validator, never its aggregate queue state.
        auto decoder = *profile_decoder_;
        const auto profile = decoder.execute_transfer(request, ExecutionContext{});
        if (!profile.fallback_reason.empty()) {
            const auto policy = binding_.override_params.find("profile_scope_policy");
            if (policy != binding_.override_params.end() && policy->second == "matching_only" &&
                (profile.fallback_reason == "NETWORK_PROFILE_COLLECTIVE_MISMATCH" ||
                 profile.fallback_reason == "NETWORK_PROFILE_MESSAGE_RANGE_MISMATCH")) return {};
            return profile.fallback_reason;
        }
        if (profile.profile_selection != "portable_fallback") {
            if (flows.size() != 1) return "NETWORK_PROFILE_AGGREGATE_FLOW_UNSUPPORTED";
            const auto selected = path(flows.front().source, flows.front().destination);
            if (selected.size() != 1) return "NETWORK_PROFILE_PATH_SCOPE_UNSUPPORTED";
            if (selected.front().calibration_link_id != binding_.override_params.at("profile_link_id"))
                return "NETWORK_PROFILE_PATH_LINK_MISMATCH";
        }
    }
    if (flows.empty()) {
        return "route_unavailable";
    }
    for (const auto &flow : flows) {
        if (flow.source != flow.destination && path(flow.source, flow.destination).empty()) {
            return "route_unavailable";
        }
    }
    return {};
}

TransferResult FlowDesFabricModule::execute_transfer(const TransferRequest &request,
                                                     const ExecutionContext &context) {
    TransferResult result;
    if (endpoint_enabled_) {
        result.start_time_ps = result.finish_time_ps = context.logical_time_ps;
        result.fallback_reason = "ENDPOINT_ASYNC_REQUIRED";
        return result;
    }
    TransferResult calibrated;
    bool selected_profile = false;
    if (profile_decoder_) {
        const auto reason = preflight_transfer(request);
        if (!reason.empty()) { result.start_time_ps = result.finish_time_ps = context.logical_time_ps; result.fallback_reason = reason; return result; }
        auto decoder = *profile_decoder_;
        calibrated = decoder.execute_transfer(request, ExecutionContext{});
        if (!calibrated.fallback_reason.empty()) {
            calibrated.profile_selection = "portable_fallback";
            calibrated.profile_claim_scope = "exploratory";
#define COPY_BIND(k) calibrated.k = binding_.override_params.at(#k);
            COPY_BIND(profile_id) COPY_BIND(profile_asset_id) COPY_BIND(profile_asset_sha256)
            COPY_BIND(profile_source_id) COPY_BIND(profile_generation_path) COPY_BIND(profile_source_mode)
            COPY_BIND(profile_calibration_level)
#undef COPY_BIND
            result.resource_usage["profile_scope_fallback"] = 1;
        }
        selected_profile = calibrated.profile_selection != "portable_fallback";
#define COPY(k) result.k = calibrated.k;
        COPY(profile_id) COPY(profile_selection) COPY(profile_asset_id) COPY(profile_asset_sha256)
        COPY(profile_source_id) COPY(profile_generation_path) COPY(profile_source_mode)
        COPY(profile_calibration_level) COPY(profile_claim_scope)
#undef COPY
    }
    result.start_time_ps = context.logical_time_ps;
    result.elapsed_time_includes_queue_delay = true;
    result.has_service_busy_time = true;
    const auto flows = expand_logical_flows(request);
    if (flows.empty()) {
        result.finish_time_ps = context.logical_time_ps;
        result.fallback_reason = "route_unavailable";
        return result;
    }

    SimTime round_start = context.logical_time_ps;
    SimTime round_finish = round_start;
    size_t active_round = flows.front().round;
    size_t path_hops = 0;
    size_t completed_flows = 0;
    std::uint64_t transmitted_bytes = 0;
    std::vector<std::pair<SimTime, SimTime>> service_intervals;
    for (const auto &flow : flows) {
        if (flow.round != active_round) {
            round_start = round_finish;
            active_round = flow.round;
        }
        const auto selected_path = path(flow.source, flow.destination);
        if (selected_path.empty() && flow.source != flow.destination) {
            result.finish_time_ps = round_finish;
            result.fallback_reason = "route_unavailable";
            break;
        }
        path_hops += selected_path.size();
        result.actual_path.push_back(flow.source);
        for (const auto &link : selected_path) {
            result.actual_path.push_back(link.destination);
            result.link_endpoints.emplace(link.id, std::make_pair(link.source, link.destination));
        }
        result.execution_events.push_back(
            event(FabricEventKind::RouteSelected, request, {}, round_start, 0));

        bool inject_loss =
            loss_every_n_transfers_ != 0 && (++transfer_sequence_ % loss_every_n_transfers_) == 0;
        if (random_loss_ppm_) {
            // Explicit versioned xorshift64 stream; physical owner state survives
            // both clone and archive. This is synthetic reliability exploration.
            random_state_ ^= random_state_ << 13;
            random_state_ ^= random_state_ >> 7;
            random_state_ ^= random_state_ << 17;
            ++transfer_sequence_;
            inject_loss = random_state_ % 1000000 < random_loss_ppm_;
        }
        const size_t attempts = inject_loss && max_retransmissions_ > 0 ? 2 : 1;
        SimTime cursor = round_start;
        for (size_t attempt = 0; attempt < attempts; ++attempt) {
            transmitted_bytes += static_cast<std::uint64_t>(flow.bytes);
            for (const auto &link : selected_path) {
                result.execution_events.push_back(
                    event(FabricEventKind::Enqueue, request, link.id, cursor, attempt));
                const SimTime service_start = std::max(cursor, port_available_ps_[link.id]);
                if (service_start > cursor) {
                    result.queue_delay_ps = checked_network_add(result.queue_delay_ps, service_start - cursor);
                    ++result.flow_control_stall_count;
                    result.execution_events.push_back(
                        event(FabricEventKind::CreditWait, request, link.id, cursor, attempt));
                }
                result.execution_events.push_back(
                    event(FabricEventKind::Dequeue, request, link.id, service_start, attempt));
                result.execution_events.push_back(
                    event(FabricEventKind::ServiceStart, request, link.id, service_start, attempt));
                const SimTime serialization = selected_profile ? calibrated.serialization_delay_ps
                                                               : serialization_time(flow.bytes, link.bandwidth_gbps);
                result.serialization_delay_ps = checked_network_add(result.serialization_delay_ps, serialization);
                const SimTime service_complete = checked_network_add(checked_network_add(service_start, serialization),
                    selected_profile ? calibrated.service_delay_ps : 0);
                if (selected_profile) result.service_delay_ps = checked_network_add(result.service_delay_ps, calibrated.service_delay_ps);
                service_intervals.emplace_back(service_start, service_complete);
                const SimTime propagation = selected_profile ? calibrated.propagation_delay_ps : link.latency_ps;
                const SimTime propagation_complete = checked_network_add(service_complete, propagation);
                result.propagation_delay_ps = checked_network_add(result.propagation_delay_ps, propagation);
                port_available_ps_[link.id] = service_complete;
                result.execution_events.push_back(event(FabricEventKind::ServiceComplete, request,
                                                        link.id, service_complete, attempt));
                result.execution_events.push_back(event(FabricEventKind::CreditReturn, request,
                                                        link.id, propagation_complete, attempt));
                cursor = propagation_complete;
            }
            if (inject_loss && attempt == 0) {
                result.execution_events.push_back(
                    event(FabricEventKind::PacketLoss, request, {}, cursor, attempt));
                if (max_retransmissions_ == 0) {
                    result.fallback_reason = "retransmission_exhausted";
                    break;
                }
                result.execution_events.push_back(
                    event(FabricEventKind::Retransmission, request, {}, cursor, attempt + 1));
                ++result.retransmission_count;
            }
        }
        if (selected_profile) {
            cursor = checked_network_add(cursor, calibrated.completion_delay_ps);
            result.completion_delay_ps = checked_network_add(result.completion_delay_ps, calibrated.completion_delay_ps);
        }
        round_finish = std::max(round_finish, cursor);
        if (!result.fallback_reason.empty())
            break;
        ++completed_flows;
    }

    result.finish_time_ps = round_finish;
    result.congestion_delay_ps = 0;
    result.service_busy_time_ps = Core::occupied_interval_time(std::move(service_intervals));
    result.resource_usage["service_busy_time_ps"] =
        static_cast<double>(result.service_busy_time_ps);
    result.resource_usage["path_hops"] = static_cast<double>(path_hops);
    result.resource_usage["logical_flows"] = static_cast<double>(flows.size());
    result.resource_usage["completed_flows"] = static_cast<double>(completed_flows);
    const size_t realized_rounds = active_round + 1;
    result.resource_usage["collective_rounds"] = static_cast<double>(realized_rounds);
    result.resource_usage["retransmissions"] = static_cast<double>(result.retransmission_count);
    result.resource_usage["transmitted_bytes"] = static_cast<double>(transmitted_bytes);
    std::stable_sort(result.execution_events.begin(), result.execution_events.end(),
                     [](const FabricExecutionEvent &lhs, const FabricExecutionEvent &rhs) {
                         return lhs.time_ps < rhs.time_ps;
                     });
    if (result.fallback_reason.empty()) {
        result.execution_events.push_back(event(FabricEventKind::TransferComplete, request, {},
                                                round_finish, result.retransmission_count));
    }

    stats_.total_bytes += transmitted_bytes;
    stats_.total_queue_delay_us += static_cast<double>(result.queue_delay_ps) / 1e6;
    stats_.total_congestion_delay_us += static_cast<double>(result.congestion_delay_ps) / 1e6;
    stats_.total_runtime_us += static_cast<double>(round_finish - context.logical_time_ps) / 1e6;
    ++stats_.transfers_executed;
    stats_.total_algorithm_rounds += static_cast<double>(realized_rounds);
    if (result.queue_delay_ps != 0)
        stats_.hotspots.push_back(request.phase_id);
    return result;
}

void FlowDesFabricModule::configure_endpoint_service() {
    if (domain_.member_devices.size() != 2 || links_.size() != 2 ||
        links_.front().source == links_.front().destination || profile_decoder_ ||
        loss_every_n_transfers_ || random_loss_ppm_ ||
        binding_.override_params.count("background_bytes_after_first_submit_ps") ||
        binding_.override_params.count("capacity_changes_after_first_submit_ps")) {
        configuration_error_ = "ENDPOINT_SERVICE_REQUIRES_PLAIN_POINT_TO_POINT";
        return;
    }
    const std::string prefix = "endpoint.";
    const std::string sm_suffix = ".sm_fraction";
    const std::string copy_suffix = ".copy_fraction";
    std::set<std::string> protocols;
    for (const auto &entry : binding_.override_params) {
        const auto &name = entry.first;
        if (name.compare(0, prefix.size(), prefix) != 0)
            continue;
        const auto suffix_pos = name.find('.', prefix.size());
        if (suffix_pos == std::string::npos || suffix_pos == prefix.size() ||
            (name.substr(suffix_pos) != sm_suffix && name.substr(suffix_pos) != copy_suffix)) {
            configuration_error_ = "ENDPOINT_PROFILE_KEY_INVALID";
            return;
        }
        protocols.insert(name.substr(prefix.size(), suffix_pos - prefix.size()));
    }
    for (const auto &protocol : protocols) {
        const auto key = prefix + protocol;
        const double sm = parameter(binding_, key + sm_suffix, 0, configuration_error_);
        const double copy = parameter(binding_, key + copy_suffix, 0, configuration_error_);
        if (sm <= 0 || sm > 1 || copy <= 0 || copy > 1) {
            configuration_error_ = "ENDPOINT_PROFILE_REQUIRES_TWO_FRACTIONS_IN_0_1";
            return;
        }
        endpoint_profiles_.emplace(protocol, EndpointFractions{sm, copy});
    }
    const std::string prefix_rule = "endpoint_rule.";
    std::set<std::string> operations;
    for (const auto &[name, value] : binding_.override_params) {
        if (name.rfind(prefix_rule, 0) != 0) continue;
        auto split = name.find('.', prefix_rule.size());
        if (split == std::string::npos || split == prefix_rule.size() ||
            (name.substr(split) != ".primitive" && name.substr(split) != ".protocol" &&
             name.substr(split) != ".service_gbps")) {
            configuration_error_ = "ENDPOINT_RULE_KEY_INVALID";
            return;
        }
        operations.insert(name.substr(prefix_rule.size(), split - prefix_rule.size()));
    }
    for (const auto &op : operations) {
        const auto key = prefix_rule + op + ".";
        const auto &params = binding_.override_params;
        auto primitive = params.find(key + "primitive");
        if (primitive == params.end() ||
            (primitive->second != "sm_read" && primitive->second != "sm_write" &&
             primitive->second != "copy_read" && primitive->second != "copy_write")) {
            configuration_error_ = "ENDPOINT_RULE_PRIMITIVE_INVALID";
            return;
        }
        const auto &kind = primitive->second;
        const bool sm = kind.rfind("sm_", 0) == 0;
        auto protocol = params.find(key + "protocol");
        if (sm ? protocol == params.end() || !endpoint_profiles_.count(protocol->second)
               : protocol != params.end()) {
            configuration_error_ = "ENDPOINT_RULE_PROTOCOL_INVALID";
            return;
        }
        const auto rate = parameter(binding_, key + "service_gbps", 0, configuration_error_);
        if (params.count(key + "service_gbps") && rate <= 0) {
            configuration_error_ = "ENDPOINT_RULE_SERVICE_INVALID";
            return;
        }
        endpoint_rules_.emplace(op, EndpointRule{
            sm ? EndpointPath::Sm : EndpointPath::CopyEngine,
            kind == "sm_read" || kind == "copy_read",
            sm ? protocol->second : "", rate});
    }
    endpoint_enabled_ = configuration_error_.empty();
}

void FlowDesFabricModule::bind_endpoint(TransferRequest &request) const {
    if (!endpoint_enabled_) return;
    if (request.src_endpoints.size() != 1 || request.dst_endpoints.size() != 1 ||
        request.endpoint_path != EndpointPath::Unspecified || !request.endpoint_issuer.empty() ||
        !request.endpoint_protocol.empty() || request.isolated_service_ps)
        throw std::invalid_argument("ENDPOINT_RULE_REQUIRES_UNTYPED_POINT_TO_POINT");
    const auto match = endpoint_rules_.find(request.collective_type);
    if (match == endpoint_rules_.end())
        throw std::invalid_argument("ENDPOINT_RULE_MISSING: " + request.collective_type);
    const auto &rule = match->second;
    if (rule.service_gbps > 0) {
        const auto service = std::ceil(request.message_bytes * 8000.0L / rule.service_gbps);
        if (!std::isfinite(service) || service >= std::numeric_limits<SimTime>::max())
            throw std::overflow_error("ENDPOINT_RULE_SERVICE_OVERFLOW");
        request.isolated_service_ps = static_cast<SimTime>(service);
    }
    // Data flows from source to destination, while a peer read is launched at the destination.
    request.endpoint_issuer = rule.read ? request.dst_endpoints.front() : request.src_endpoints.front();
    request.endpoint_path = rule.path;
    request.endpoint_protocol = rule.protocol;
}

FlowDesFabricModule::AsyncUpdate FlowDesFabricModule::submit_endpoint(const TransferRequest &request,
                                                                     SimTime now) {
    if (request.phase_id.empty() || endpoint_submitted_.count(request.phase_id) ||
        request.endpoint_issuer.empty() || !request.message_bytes ||
        (request.endpoint_path != EndpointPath::CopyEngine && request.endpoint_path != EndpointPath::Sm) ||
        request.src_endpoints.size() != 1 ||
        request.dst_endpoints.size() != 1) {
        throw std::invalid_argument("ENDPOINT_TRANSFER_REQUIRES_TYPED_POINT_TO_POINT");
    }
    const auto selected = path(request.src_endpoints.front(), request.dst_endpoints.front());
    if (selected.size() != 1 || !std::isfinite(selected.front().bandwidth_gbps))
        throw std::invalid_argument("ENDPOINT_TRANSFER_REQUIRES_PHYSICAL_LINK");
    const auto &link = selected.front();
    EndpointFractions profile{1, 1};
    if (request.endpoint_path == EndpointPath::Sm) {
        const auto match = endpoint_profiles_.find(request.endpoint_protocol);
        if (match == endpoint_profiles_.end())
            throw std::invalid_argument("ENDPOINT_TRANSFER_PROFILE_MISSING");
        profile = match->second;
    }
    const auto bytes = static_cast<long double>(request.message_bytes);
    const auto capacity = static_cast<long double>(link.bandwidth_gbps) / 8000;
    const auto cap = request.isolated_service_ps
                         ? std::min(capacity, bytes / request.isolated_service_ps)
                         : capacity;
    const auto wire = std::ceil(bytes / cap);
    if (!std::isfinite(wire) ||
        wire >= static_cast<long double>(std::numeric_limits<SimTime>::max() - now) ||
        link.latency_ps > std::numeric_limits<SimTime>::max() - now - static_cast<SimTime>(wire)) {
        throw std::overflow_error("ENDPOINT_SERVICE_TIME_OVERFLOW");
    }

    auto progress = advance_endpoint_clock(now);
    endpoint_submitted_.insert(request.phase_id);
    endpoint_transfers_.emplace(request.phase_id,
        EndpointTransfer{link.id, request.endpoint_issuer, request.endpoint_path,
                         profile, bytes, capacity, cap});
    async_transfers_.emplace(request.phase_id,
        AsyncTransfer{request, now, link.latency_ps, static_cast<SimTime>(wire), link.id, false, {}});
    schedule_endpoint_wake(progress);
    return finish_async(std::move(progress), now);
}

Core::SharedLinkProgress FlowDesFabricModule::advance_endpoint_clock(SimTime now) {
    if (now < endpoint_time_ps_ || (endpoint_wake_ps_ && now > *endpoint_wake_ps_))
        throw std::invalid_argument("ENDPOINT_EVENT_ORDER_INVALID");

    Core::SharedLinkProgress progress;
    const auto elapsed = now - endpoint_time_ps_;
    auto transfer = endpoint_transfers_.begin();
    while (transfer != endpoint_transfers_.end()) {
        auto &state = transfer->second;
        if (elapsed >= std::ceil(state.remaining_bytes / state.rate_bytes_per_ps)) {
            progress.completed.push_back(transfer->first);
            transfer = endpoint_transfers_.erase(transfer);
        } else {
            state.remaining_bytes -= elapsed * state.rate_bytes_per_ps;
            ++transfer;
        }
    }
    endpoint_time_ps_ = now;
    return progress;
}

void FlowDesFabricModule::schedule_endpoint_wake(Core::SharedLinkProgress &progress) {
    std::map<std::string, std::vector<EndpointTransfer *>> directions;
    std::set<std::string> copy_issuers;
    std::map<std::string, double> copy_fractions;
    for (auto &entry : endpoint_transfers_) {
        auto &state = entry.second;
        directions[state.link].push_back(&state);
        if (state.path == EndpointPath::CopyEngine) {
            copy_issuers.insert(state.issuer);
        } else {
            auto result = copy_fractions.emplace(state.issuer, state.profile.copy);
            result.first->second = std::min(result.first->second, state.profile.copy);
        }
    }
    endpoint_wake_ps_.reset();
    for (auto &entry : directions) {
        auto &flows = entry.second;
        std::stable_sort(flows.begin(), flows.end(), [](const auto *a, const auto *b) {
            return a->cap_bytes_per_ps < b->cap_bytes_per_ps;
        });
        auto available = flows.front()->capacity_bytes_per_ps;
        auto unscheduled = flows.size();
        for (auto *state : flows) {
            // Cap-aware fair allocation on each wire, before independent endpoint stalls.
            const auto allocated = std::min(state->cap_bytes_per_ps, available / unscheduled--);
            available -= allocated;
            auto rate = allocated;
            if (state->path == EndpointPath::CopyEngine) {
                const auto fraction = copy_fractions.find(state->issuer);
                if (fraction != copy_fractions.end())
                    rate *= fraction->second;
            } else if (copy_issuers.count(state->issuer)) {
                rate *= state->profile.sm;
            }
            state->rate_bytes_per_ps = rate;
            const auto duration = std::max(1.0L, std::ceil(state->remaining_bytes / rate));
            if (!std::isfinite(duration) ||
                duration >= static_cast<long double>(std::numeric_limits<SimTime>::max() - endpoint_time_ps_))
                throw std::overflow_error("ENDPOINT_SERVICE_WAKE_OVERFLOW");
            const auto wake = endpoint_time_ps_ + static_cast<SimTime>(duration);
            if (!endpoint_wake_ps_ || wake < *endpoint_wake_ps_)
                endpoint_wake_ps_ = wake;
        }
    }
    progress.epoch = ++endpoint_epoch_;
    progress.wake_ps = endpoint_wake_ps_;
}

FlowDesFabricModule::AsyncUpdate FlowDesFabricModule::submit_async(const TransferRequest &r, SimTime now) {
    if (endpoint_enabled_) return submit_endpoint(r, now);
    if (!shared_service_) throw std::runtime_error("SHARED_LINK_MODE_REQUIRED");
    const auto flows = expand_logical_flows(r);
    if (flows.size() != 1 || path(flows.front().source, flows.front().destination).size() != 1)
        throw std::runtime_error("SHARED_LINK_SINGLE_HOP_TRANSFER_REQUIRED");
    if (!r.message_bytes || r.message_bytes > std::numeric_limits<uint64_t>::max()/8000 || async_transfers_.count(r.phase_id))
        throw std::runtime_error("SHARED_LINK_TRANSFER_INVALID");
    const auto link = path(flows.front().source, flows.front().destination).front();
    auto progress = shared_service_->submit(r.phase_id, r.message_bytes*8000, now);
    async_transfers_.emplace(r.phase_id, AsyncTransfer{r,now,link.latency_ps,
        serialization_time(r.message_bytes, static_cast<double>(shared_service_->state().capacity_bytes_per_ps)),link.id,false,{}});
    async_boundaries_.push_back(shared_service_->state());
    return finish_async(std::move(progress),now);
}
FlowDesFabricModule::AsyncUpdate FlowDesFabricModule::submit_background_async(const std::string &id, uint64_t bytes, SimTime now) {
    if (!shared_service_ || !bytes || bytes > std::numeric_limits<uint64_t>::max()/8000)
        throw std::runtime_error("SHARED_LINK_BACKGROUND_INVALID");
    auto progress = shared_service_->submit(id, bytes*8000, now);
    TransferRequest r; r.phase_id=id; r.message_bytes=bytes;
    async_transfers_.emplace(id, AsyncTransfer{r,now,0,
        serialization_time(bytes,static_cast<double>(shared_service_->state().capacity_bytes_per_ps)),"shared-background",true,{}});
    async_boundaries_.push_back(shared_service_->state());
    return finish_async(std::move(progress),now);
}
FlowDesFabricModule::AsyncUpdate FlowDesFabricModule::advance_async(uint64_t epoch, SimTime now) {
    if (endpoint_enabled_) {
        if (epoch != endpoint_epoch_) {
            AsyncUpdate stale;
            stale.progress.stale = true;
            return stale;
        }
        if (!endpoint_wake_ps_ || *endpoint_wake_ps_ != now)
            throw std::invalid_argument("ENDPOINT_WAKE_TIME_MISMATCH");
        auto progress = advance_endpoint_clock(now);
        schedule_endpoint_wake(progress);
        return finish_async(std::move(progress), now);
    }
    if (!shared_service_) throw std::runtime_error("SHARED_LINK_MODE_REQUIRED");
    return finish_async(shared_service_->wake(epoch,now),now);
}
FlowDesFabricModule::AsyncUpdate FlowDesFabricModule::change_capacity_async(uint64_t rate, SimTime now) {
    if (!shared_service_) throw std::runtime_error("SHARED_LINK_MODE_REQUIRED");
    auto progress = shared_service_->capacity(rate,now);
    async_boundaries_.push_back(shared_service_->state());
    return finish_async(std::move(progress),now);
}
FlowDesFabricModule::AsyncUpdate FlowDesFabricModule::finish_async(Core::SharedLinkProgress progress, SimTime now) {
    AsyncUpdate update; update.progress={std::move(progress.completed),progress.wake_ps,progress.epoch,progress.stale};
    if (update.progress.stale) return update;
    for (const auto &id : update.progress.completed) {
        const auto transfer = async_transfers_.at(id);
        ++async_completed_; async_bytes_ += transfer.request.message_bytes;
        stats_.total_bytes += static_cast<std::uint64_t>(transfer.request.message_bytes); ++stats_.transfers_executed;
        // Sum of transfer spans, as in the legacy stats contract; utilization uses the shared-resource interval union.
        stats_.total_runtime_us += static_cast<double>(now-transfer.start+transfer.latency)/1e6;
        stats_.total_algorithm_rounds += static_cast<double>(transfer.request.collective_rounds);
        if (!transfer.pressure_events.empty() || pressured_.count(id))
            stats_.hotspots.push_back(id);
        if (!transfer.background) {
            TransferResult result;
            result.start_time_ps=transfer.start;
            if (now > std::numeric_limits<SimTime>::max()-transfer.latency)
                throw std::overflow_error("SHARED_LINK_PROPAGATION_OVERFLOW");
            result.finish_time_ps=now+transfer.latency;
            result.serialization_delay_ps=transfer.solo;
            result.resource_usage["shared_service_excess_ps"]=static_cast<double>(now-transfer.start > transfer.solo ? now-transfer.start-transfer.solo : 0);
            result.propagation_delay_ps=transfer.latency;
            result.link_endpoints[transfer.link]={transfer.request.src_endpoints.front(),transfer.request.dst_endpoints.front()};
            result.service_busy_time_ps=now-transfer.start; result.has_service_busy_time=true;
            result.elapsed_time_includes_queue_delay=true;
            result.actual_path={transfer.request.src_endpoints.front(),transfer.request.dst_endpoints.front()};
            result.execution_events={event(FabricEventKind::ServiceStart,transfer.request,transfer.link,transfer.start,0),
                event(FabricEventKind::ServiceComplete,transfer.request,transfer.link,now,0),
                event(FabricEventKind::CreditReturn,transfer.request,transfer.link,result.finish_time_ps,0),
                event(FabricEventKind::TransferComplete,transfer.request,"",result.finish_time_ps,0)};
            result.execution_events.insert(result.execution_events.end(),transfer.pressure_events.begin(),transfer.pressure_events.end());
            if (pressured_.count(id)) result.execution_events.push_back(event(FabricEventKind::CapacityPressureEnd,transfer.request,transfer.link,now,0));
            if (endpoint_enabled_) {
                result.resource_usage["transmitted_bytes"] = static_cast<double>(transfer.request.message_bytes);
                std::stable_sort(result.execution_events.begin(), result.execution_events.end(),
                    [](const auto &a, const auto &b) {
                        if (a.time_ps != b.time_ps)
                            return a.time_ps < b.time_ps;
                        return a.kind != FabricEventKind::TransferComplete &&
                               b.kind == FabricEventKind::TransferComplete;
                    });
            }
            update.completed.emplace_back(id,std::move(result));
        }
        async_transfers_.erase(id);
    }
    std::set<std::string> active_pressure;
    if (endpoint_enabled_) {
        for (const auto &[id, transfer] : endpoint_transfers_) {
            if (transfer.rate_bytes_per_ps < transfer.cap_bytes_per_ps)
                active_pressure.insert(id);
        }
    } else if (shared_service_->state().remaining_bytes.size()>1 || shared_service_->state().capacity_bytes_per_ps<initial_shared_capacity_) {
        for (const auto &[id,work] : shared_service_->state().remaining_bytes) {
            (void)work;
            if (!async_transfers_.at(id).background) active_pressure.insert(id);
        }
    }
    for (const auto &id : pressured_) if (!active_pressure.count(id)) {
        update.pressure_changes.emplace_back(id,false);
        const auto transfer=async_transfers_.find(id);
        if (transfer!=async_transfers_.end()) transfer->second.pressure_events.push_back(event(FabricEventKind::CapacityPressureEnd,transfer->second.request,transfer->second.link,now,0));
    }
    for (const auto &id : active_pressure) if (!pressured_.count(id)) {
        update.pressure_changes.emplace_back(id,true);
        auto &transfer=async_transfers_.at(id);
        transfer.pressure_events.push_back(event(FabricEventKind::CapacityPressureStart,transfer.request,transfer.link,now,0));
    }
    pressured_=std::move(active_pressure);
    return update;
}
std::string FlowDesFabricModule::async_evidence_json() const {
    if (endpoint_enabled_) {
        std::ostringstream out;
        out << "{\"mode\":\"endpoint_des\",\"completed_transfers\":" << async_completed_
            << ",\"served_bytes\":" << async_bytes_ << ",\"committed_events\":" << endpoint_epoch_
            << ",\"active_transfers\":" << endpoint_transfers_.size() << '}';
        return out.str();
    }
    if (!shared_service_) return "null";
    std::ostringstream out;
    out << "{\"mode\":\"" << service_mode_ << "\",\"service_unit\":\"byte_times_8000\",\"completed_transfers\":"
        << async_completed_ << ",\"served_bytes\":" << async_bytes_ << ",\"served_service_units\":"
        << shared_service_->served_units() << ",\"fallbacks\":" << shared_service_->fallbacks()
        << ",\"active_transfers\":" << shared_service_->state().remaining_bytes.size() << ",\"boundaries\":[";
    for (size_t i=0;i<async_boundaries_.size();++i) {
        if (i) out << ',';
        const auto &s=async_boundaries_[i];
        out << "{\"at_ps\":" << s.at_ps << ",\"epoch\":" << s.epoch << ",\"rate_gbps\":" << s.capacity_bytes_per_ps
            << ",\"detailed\":" << (s.detailed?"true":"false") << ",\"remaining_service_units\":{";
        bool first=true;
        for (const auto &[id,work]:s.remaining_bytes) { if (!first) out<<','; first=false; out<<'"'<<Core::escape_json_string(id)<<"\":"<<work; }
        out<<"}";
        if (!s.fractional_service.empty()) {
            out<<",\"fractional_service_units\":{";bool first_fraction=true;
            for (const auto &[id,f]:s.fractional_service) {
                if (!first_fraction) out<<',';
                first_fraction=false;
                out<<'"'<<Core::escape_json_string(id)<<"\":{\"numerator\":"<<f.numerator<<",\"denominator\":"<<f.denominator<<'}';
            }
            out<<'}';
        }
        out<<"}";
    }
    out<<"]}"; return out.str();
}
std::unique_ptr<FlowDesFabricModule> FlowDesFabricModule::clone_boundary_state() const {
    if (async_enabled() || !async_transfers_.empty())
        throw std::invalid_argument("BOUNDARY_ASYNC_FABRIC_STATE_UNSUPPORTED");
    auto copy = std::make_unique<FlowDesFabricModule>(module_id_, kind_);
    copy->domain_ = domain_;
    copy->binding_ = binding_;
    copy->links_ = links_;
    copy->port_available_ps_ = port_available_ps_;
    copy->stats_ = stats_;
    copy->default_bandwidth_gbps_ = default_bandwidth_gbps_;
    copy->default_latency_ps_ = default_latency_ps_;
    copy->loss_every_n_transfers_ = loss_every_n_transfers_;
    copy->max_retransmissions_ = max_retransmissions_;
    copy->transfer_sequence_ = transfer_sequence_;
    copy->random_loss_ppm_ = random_loss_ppm_;
    copy->random_state_ = random_state_;
    copy->configuration_error_ = configuration_error_;
    if (profile_decoder_)
        copy->profile_decoder_ = std::make_unique<GenericFabricModule>(*profile_decoder_);
    return copy;
}


std::string FlowDesFabricModule::reservation_boundary_state_json() const {
    if (async_enabled())
        throw std::invalid_argument("BOUNDARY_ASYNC_FABRIC_STATE_UNSUPPORTED");
    std::ostringstream out;
    out << "{\"transfer_sequence\":" << transfer_sequence_ << ",\"random_state\":" << random_state_
        << ",\"random_loss_ppm\":" << random_loss_ppm_ << ",\"ports\":{";
    bool first=true;
    for (const auto &[id,time]:port_available_ps_) { if (!first) out << ','; first=false; out << '\"' << Core::escape_json_string(id) << "\":" << time; }
    out << "}}";
    return out.str();
}

void FlowDesFabricModule::reserve_resources(const Reservation &reservation) {
    for (auto &[link, available] : port_available_ps_)
        available = std::max(available, reservation.finish_time_ps);
}

void FlowDesFabricModule::release_resources(const Reservation &) {}

ModuleStats FlowDesFabricModule::collect_stats() const {
    return stats_;
}

std::string FlowDesFabricModule::export_debug_state() const {
    std::ostringstream out;
    out << "module=" << module_id_ << ",domain=" << domain_.domain_id << ",links=" << links_.size()
        << ",transfers=" << stats_.transfers_executed;
    return out.str();
}

ExternalFabricAdapter::ExternalFabricAdapter(std::string module_id, const FabricDomainKind kind,
                                             ExternalFabricExecutor executor)
    : module_id_(std::move(module_id)), kind_(kind), executor_(std::move(executor)) {
    stats_.module_id = module_id_;
    stats_.module_kind = to_string(kind_);
    stats_.fidelity_level = to_string(FidelityLevel::DES);
}

std::string ExternalFabricAdapter::module_id() const {
    return module_id_;
}
FabricDomainKind ExternalFabricAdapter::module_kind() const {
    return kind_;
}
FidelityLevel ExternalFabricAdapter::fidelity_level() const {
    return FidelityLevel::DES;
}

void ExternalFabricAdapter::load_domain_spec(const DomainSpec &domain,
                                             const ModuleBindingSpec &binding,
                                             const TopologySpec &) {
    domain_ = domain;
    binding_ = binding;
}

bool ExternalFabricAdapter::validate_domain_spec(std::string &reason) const {
    if (domain_.domain_id.empty() || domain_.domain_type != kind_) {
        reason = "external adapter domain identity or kind does not match";
        return false;
    }
    if (!executor_) {
        reason = "external backend executor is not configured";
        return false;
    }
    reason.clear();
    return true;
}

FabricCapabilities ExternalFabricAdapter::capabilities() const {
    return {{"external"}, {"backend_defined"}, {"explicit_backend_failure"}};
}

TransferPlan ExternalFabricAdapter::plan_transfer(const TransferRequest &request) {
    return {request.phase_id + "::external_plan", domain_.domain_id, binding_.module_name, 0};
}

TransferResult ExternalFabricAdapter::execute_transfer(const TransferRequest &request,
                                                       const ExecutionContext &context) {
    TransferResult failure;
    failure.start_time_ps = context.logical_time_ps;
    failure.finish_time_ps = context.logical_time_ps;
    if (!executor_) {
        failure.fallback_reason = "external_backend_unavailable";
        return failure;
    }
    try {
        TransferResult result = executor_(request, context);
        const bool has_completion =
            !result.execution_events.empty() &&
            result.execution_events.back().kind == FabricEventKind::TransferComplete &&
            result.execution_events.back().time_ps == result.finish_time_ps;
        const bool event_times_monotonic =
            std::is_sorted(result.execution_events.begin(), result.execution_events.end(),
                           [](const FabricExecutionEvent &lhs, const FabricExecutionEvent &rhs) {
                               return lhs.time_ps < rhs.time_ps;
                           });
        const bool events_within_interval =
            std::all_of(result.execution_events.begin(), result.execution_events.end(),
                        [&](const FabricExecutionEvent &item) {
                            return item.time_ps >= result.start_time_ps &&
                                   item.time_ps <= result.finish_time_ps;
                        });
        const bool events_match_phase = std::all_of(
            result.execution_events.begin(), result.execution_events.end(),
            [&](const FabricExecutionEvent &item) { return item.phase_id == request.phase_id; });
        const SimTime elapsed_time_ps = result.finish_time_ps >= result.start_time_ps
                                            ? result.finish_time_ps - result.start_time_ps
                                            : 0;
        const bool service_busy_time_valid =
            (!result.elapsed_time_includes_queue_delay || result.has_service_busy_time) &&
            (!result.has_service_busy_time || result.service_busy_time_ps <= elapsed_time_ps);
        uint64_t explicit_queue_delay_ps = 0;
        std::map<std::pair<std::string, size_t>, std::deque<SimTime>> pending_queue_waits;
        bool explicit_queue_events_valid = true;
        for (const auto &event : result.execution_events) {
            const auto key = std::make_pair(event.link_id, event.attempt);
            if (event.kind == FabricEventKind::CreditWait) {
                pending_queue_waits[key].push_back(event.time_ps);
            } else if (event.kind == FabricEventKind::Dequeue) {
                auto pending = pending_queue_waits.find(key);
                // Inclusive-queue backends may report a normal dequeue for a hop
                // that never stalled.  Only a recorded CreditWait needs a
                // matching dequeue; an unmatched dequeue is not evidence of an
                // invalid wait interval.
                if (pending == pending_queue_waits.end() || pending->second.empty())
                    continue;
                if (event.time_ps < pending->second.front())
                    continue;
                explicit_queue_delay_ps = checked_network_add(explicit_queue_delay_ps, event.time_ps - pending->second.front());
                pending->second.pop_front();
            }
        }
        for (const auto &[_, waits] : pending_queue_waits)
            if (!waits.empty())
                explicit_queue_events_valid = false;
        const bool inclusive_queue_evidence_valid =
            !result.elapsed_time_includes_queue_delay || result.queue_delay_ps == 0 ||
            (explicit_queue_events_valid && explicit_queue_delay_ps == result.queue_delay_ps);
        const bool included_queue_origin_valid = !result.elapsed_time_includes_queue_delay ||
                                                 result.start_time_ps == context.logical_time_ps;
        const bool excluded_queue_origin_valid =
            result.elapsed_time_includes_queue_delay ||
            (result.start_time_ps >= context.logical_time_ps &&
             result.queue_delay_ps == result.start_time_ps - context.logical_time_ps);
        if (result.start_time_ps < context.logical_time_ps ||
            result.finish_time_ps < result.start_time_ps || !has_completion ||
            !event_times_monotonic || !events_within_interval || !events_match_phase ||
            !service_busy_time_valid || !inclusive_queue_evidence_valid ||
            !included_queue_origin_valid || !excluded_queue_origin_valid) {
            failure.fallback_reason = "external_backend_contract_invalid";
            return failure;
        }
        stats_.total_bytes += static_cast<std::uint64_t>(request.message_bytes);
        stats_.total_queue_delay_us += static_cast<double>(result.queue_delay_ps) / 1e6;
        stats_.total_congestion_delay_us += static_cast<double>(result.congestion_delay_ps) / 1e6;
        stats_.total_runtime_us +=
            static_cast<double>(result.finish_time_ps - context.logical_time_ps) / 1e6;
        ++stats_.transfers_executed;
        return result;
    } catch (const std::exception &) {
        failure.fallback_reason = "external_backend_failure";
        return failure;
    }
}

void ExternalFabricAdapter::reserve_resources(const Reservation &) {}
void ExternalFabricAdapter::release_resources(const Reservation &) {}
ModuleStats ExternalFabricAdapter::collect_stats() const {
    return stats_;
}

std::string ExternalFabricAdapter::export_debug_state() const {
    return "module=" + module_id_ + ",domain=" + domain_.domain_id +
           ",backend=" + (executor_ ? "configured" : "unavailable");
}

} // namespace Fabric
} // namespace TileSim
