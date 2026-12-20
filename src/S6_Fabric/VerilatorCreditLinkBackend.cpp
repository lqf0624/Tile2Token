#include "S6_Fabric/VerilatorCreditLinkBackend.h"

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#endif
#include "Vtilesim_credit_link.h"
#include "verilated.h"
#include "verilated_vcd_c.h"
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <stdexcept>

namespace TileSim {
namespace Fabric {

namespace {

constexpr const char *kWindowResultSchema = "tilesim.cycle.window_result.v1";

constexpr const char *kCreditLinkStructuralHash =
    "credit_link:v1:vc=2:q=4:flit=16:pipe=2:rx=4:service=2";

void fail_window(Core::CycleWindowResult &result, const std::string &code,
                 const std::string &message, const std::string &field_path) {
    result.result.status = Core::ResultStatus::Failed;
    result.result.errors.push_back(
        {Core::ErrorCategory::ContractViolation, code, message, field_path, false});
}

bool all_zero(const std::vector<std::size_t> &values) {
    return std::all_of(values.begin(), values.end(),
                       [](const std::size_t value) { return value == 0; });
}

bool fixed_structural_domain(const Core::CycleBoundaryState &boundary) {
    return boundary.virtual_channel_count == kCreditLinkVirtualChannels &&
           boundary.queue_capacity_flits == kCreditLinkQueueDepthFlits &&
           boundary.queue_occupancy_flits.size() == kCreditLinkVirtualChannels &&
           boundary.available_credits ==
               std::vector<std::size_t>(kCreditLinkVirtualChannels, kCreditLinkQueueDepthFlits) &&
           boundary.in_flight_flits.size() == kCreditLinkVirtualChannels &&
           boundary.link_pipeline_stages == kCreditLinkPipelineStages &&
           boundary.receive_buffer_capacity_flits == kCreditLinkReceiveDepthFlits &&
           boundary.structural_state_hash == kCreditLinkStructuralHash;
}

Core::ContractResult validate_messages(const Core::CycleBoundaryState &boundary,
                                       const std::vector<CreditLinkInput> &messages) {
    std::uint64_t total_bytes = 0;
    std::set<std::uint64_t> message_ids;
    std::uint64_t last_release = 0;
    for (const auto &message : messages) {
        if (message.release_cycle < last_release)
            return Core::contract_fail_closed(Core::ErrorCategory::ContractViolation,
                                              "CYCLE_ARRIVALS_UNORDERED",
                                              "release cycles must be nondecreasing", "messages");
        last_release = message.release_cycle;
        if (!message.valid || message.virtual_channel >= kCreditLinkVirtualChannels ||
            message.message_bytes == 0 ||
            message.message_bytes > kCreditLinkQueueDepthFlits * kCreditLinkFlitBytes ||
            !message_ids.insert(message.message_id).second) {
            return Core::contract_fail_closed(
                Core::ErrorCategory::ContractViolation, "CYCLE_MESSAGE_DOMAIN_UNSUPPORTED",
                "messages require valid unique identities, a legal VC, and 1-64 bytes", "messages");
        }
        if (message.message_bytes > std::numeric_limits<std::uint64_t>::max() - total_bytes) {
            return Core::contract_fail_closed(Core::ErrorCategory::ContractViolation,
                                              "CYCLE_MESSAGE_BYTES_OVERFLOW",
                                              "message byte total overflows uint64", "messages");
        }
        total_bytes += message.message_bytes;
    }
    if (messages.empty() || total_bytes != boundary.total_bytes) {
        return Core::contract_fail_closed(
            Core::ErrorCategory::ContractViolation, "CYCLE_MESSAGE_BYTES_MISMATCH",
            "message bytes must be nonempty and equal the boundary total", "messages");
    }
    return Core::contract_success();
}

CreditLinkSnapshot read_snapshot(const Vtilesim_credit_link &model) {
    CreditLinkSnapshot snapshot;
    snapshot.input_ready = model.in_ready;
    snapshot.input_accepted = model.in_accepted;
    snapshot.grant_valid = model.grant_valid;
    snapshot.grant_virtual_channel = model.grant_vc;
    snapshot.completion_valid = model.completion_valid;
    snapshot.completion_message_id = model.completion_message_id;
    snapshot.cycle = model.cycle_count;
    snapshot.accepted_bytes = model.accepted_bytes;
    snapshot.delivered_bytes = model.delivered_bytes;
    snapshot.queue_occupancy_flits = {model.queue_occupancy_vc0, model.queue_occupancy_vc1};
    snapshot.available_credits = {model.available_credits_vc0, model.available_credits_vc1};
    snapshot.link_pipeline_occupancy = model.link_pipeline_occupancy;
    snapshot.receive_buffer_occupancy_flits = model.receive_buffer_occupancy;
    snapshot.downstream_remaining_service_cycles = model.downstream_remaining_service_cycles;
    snapshot.flow_control_stall_cycles = model.flow_control_stall_cycles;
    return snapshot;
}

void drive_input(Vtilesim_credit_link &model, const CreditLinkInput *input,
                 const bool allow_injection) {
    model.allow_injection = allow_injection;
    model.in_valid = input != nullptr && input->valid;
    model.in_vc = input == nullptr ? 0 : input->virtual_channel;
    model.in_message_id = input == nullptr ? 0 : input->message_id;
    model.in_message_bytes = input == nullptr ? 0 : input->message_bytes;
}

std::string observables_digest(const Core::CycleObservables &observables) {
    std::ostringstream serialized;
    serialized << observables.elapsed_cycles << ':' << observables.accepted_bytes << ':'
               << observables.delivered_bytes << ':' << observables.arbitration_grant_count << ':'
               << observables.link_active_cycles << ':'
               << observables.max_receive_buffer_occupancy_flits << ':'
               << observables.credits_consumed << ':' << observables.credits_returned << ':'
               << observables.flow_control_stall_cycles;
    for (const auto value : observables.max_queue_occupancy_flits) {
        serialized << ':' << value;
    }
    for (const auto value : observables.completion_cycles) {
        serialized << ':' << value;
    }
    std::uint64_t hash = 1469598103934665603ULL;
    for (const unsigned char value : serialized.str()) {
        hash ^= value;
        hash *= 1099511628211ULL;
    }
    std::ostringstream result;
    result << std::hex << hash;
    return result.str();
}

void tick(Vtilesim_credit_link &model, VerilatedVcdC *trace, std::uint64_t &timestamp) {
    model.clk = 0;
    model.eval();
    if (trace != nullptr) {
        trace->dump(timestamp++);
    }
    model.clk = 1;
    model.eval();
    if (trace != nullptr) {
        trace->dump(timestamp++);
    }
}

} // namespace

Core::ExternalBackendDescriptor VerilatorCreditLinkBackend::descriptor() {
    Core::ExternalBackendDescriptor result;
    result.backend_id = "verilator-credit-link";
    result.backend_kind = "rtl_cycle";
    result.backend_version = TILESIM_VERILATOR_PACKAGE_REVISION;
    result.supported_request_schemas = {Core::kCycleWindowSchemaVersion};
    result.supported_result_schemas = {kWindowResultSchema};
    result.fidelity = Core::FidelityTier::Cycle;
    result.available = true;
    result.deterministic = true;
    return result;
}

Core::CycleToolchainIdentity VerilatorCreditLinkBackend::toolchain_identity() {
    return {"verilator", TILESIM_VERILATOR_PACKAGE_REVISION, TILESIM_CREDIT_LINK_RTL_SHA256,
            TILESIM_CREDIT_LINK_BUILD_MANIFEST_SHA256};
}

VerilatorCreditLinkRun VerilatorCreditLinkBackend::run(const Core::CycleWindowRequest &request,
                                                       const std::vector<CreditLinkInput> &messages,
                                                       const std::string &waveform_path) const {
    VerilatorCreditLinkRun run;
    run.window_result.window_id = request.window_id;
    run.window_result.toolchain = toolchain_identity();
    run.backend_result.result_schema = kWindowResultSchema;
    run.backend_result.backend_id = descriptor().backend_id;
    run.backend_result.backend_version = descriptor().backend_version;
    run.backend_result.run_id = request.boundary.run_id;
    run.backend_result.attempt_id = request.boundary.attempt_id;
    run.backend_result.object_id = request.boundary.flow_id;
    run.backend_result.phase_id = "cycle_window";
    run.backend_result.start_time_ps = request.boundary.boundary_time_ps;

    run.window_result.result = Core::validate_cycle_window_request(request, true);
    if (!run.window_result.result.succeeded()) {
        return run;
    }
    if (request.toolchain.backend_name != run.window_result.toolchain.backend_name ||
        request.toolchain.backend_version != run.window_result.toolchain.backend_version ||
        request.toolchain.rtl_source_hash != run.window_result.toolchain.rtl_source_hash ||
        request.toolchain.build_manifest_hash != run.window_result.toolchain.build_manifest_hash) {
        run.window_result.result.status = Core::ResultStatus::Failed;
        run.window_result.result.errors.push_back(
            {Core::ErrorCategory::ContractViolation, "CYCLE_TOOLCHAIN_IDENTITY_MISMATCH",
             "requested Cycle toolchain identity does not match the built RTL backend",
             "toolchain"});
        return run;
    }
    if (!fixed_structural_domain(request.boundary)) {
        fail_window(run.window_result, "CYCLE_STRUCTURAL_DOMAIN_UNSUPPORTED",
                    "boundary structure does not match the fixed v1 credit-link RTL domain",
                    "boundary");
        return run;
    }
    if (request.boundary.accepted_bytes != 0 || request.boundary.delivered_bytes != 0 ||
        request.boundary.link_pipeline_occupancy != 0 ||
        request.boundary.receive_buffer_occupancy_flits != 0 ||
        request.boundary.downstream_remaining_service_cycles != 0 ||
        !all_zero(request.boundary.queue_occupancy_flits) ||
        !all_zero(request.boundary.in_flight_flits)) {
        fail_window(run.window_result, "CYCLE_NONEMPTY_BOUNDARY_RECONSTRUCTION_UNSUPPORTED",
                    "v1 RTL backend only accepts an exact empty structural boundary; nonempty "
                    "state fails closed",
                    "boundary");
        return run;
    }
    if (request.boundary.recoverability == Core::BoundaryRecoverability::Bounded) {
        run.window_result.result.status = Core::ResultStatus::Failed;
        run.window_result.result.errors.push_back(
            {Core::ErrorCategory::ContractViolation,
             "CYCLE_BOUNDED_BOUNDARY_REQUIRES_SENSITIVITY_RUN",
             "bounded initial state must be evaluated through the sensitivity entry point",
             "boundary.recoverability", false});
        return run;
    }
    const Core::ContractResult message_result = validate_messages(request.boundary, messages);
    if (!message_result.succeeded()) {
        run.window_result.result = message_result;
        return run;
    }
    if (request.replay_arrivals_during_warmup &&
        std::any_of(messages.begin(), messages.end(), [&](const auto &message) {
            return message.release_cycle > request.warm_up_cycles + request.measurement_cycles;
        })) {
        fail_window(run.window_result, "CYCLE_ARRIVAL_OUTSIDE_WINDOW",
                    "drain cannot introduce new arrivals outside the declared observation window",
                    "messages");
        return run;
    }
    if (request.capture_waveform && waveform_path.empty()) {
        fail_window(run.window_result, "CYCLE_WAVEFORM_PATH_REQUIRED",
                    "waveform capture requires a nonempty artifact path", "waveform_path");
        return run;
    }

    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(request.timeout_ms);
    const auto timed_out = [&]() { return std::chrono::steady_clock::now() >= deadline; };
    const auto fail_timeout = [&]() {
        run.backend_result.timed_out = true;
        run.backend_result.completed = false;
        fail_window(run.window_result, "CYCLE_EXECUTION_TIMEOUT",
                    "RTL Cycle execution exceeded the declared wall-clock deadline", "timeout_ms");
    };

    VerilatedContext context;
    context.threads(1); // The fixed credit-link RTL is single-threaded, including offline replay.
    context.traceEverOn(request.capture_waveform);
    Vtilesim_credit_link model(&context);
    std::unique_ptr<VerilatedVcdC> trace;
    if (request.capture_waveform) {
        trace = std::make_unique<VerilatedVcdC>();
        model.trace(trace.get(), 4);
        trace->open(waveform_path.c_str());
        run.window_result.waveform_artifact_id = waveform_path;
    }

    std::uint64_t timestamp = 0;
    model.rst_n = 0;
    model.reset_rr_next = request.boundary.round_robin_next_vc;
    drive_input(model, nullptr, false);
    tick(model, trace.get(), timestamp);
    tick(model, trace.get(), timestamp);
    model.rst_n = 1;

    std::size_t next_message = 0;
    std::vector<std::size_t> maximum_queues(kCreditLinkVirtualChannels, 0);
    std::size_t maximum_receive = 0;
    std::size_t grants = 0;
    std::size_t link_active_cycles = 0;
    std::size_t credits_consumed = 0;
    std::size_t credits_returned = 0;
    std::size_t total_credits_consumed = 0;
    std::size_t total_credits_returned = 0;
    std::vector<std::size_t> previous_credits(kCreditLinkVirtualChannels,
                                              kCreditLinkQueueDepthFlits);

    auto execute_cycle = [&](const bool allow_injection, const bool measure) {
        const CreditLinkInput *input = allow_injection && next_message < messages.size() &&
                                               messages[next_message].release_cycle <=
                                                   static_cast<std::uint64_t>(model.cycle_count) + 1
                                           ? &messages[next_message]
                                           : nullptr;
        drive_input(model, input, allow_injection);
        model.eval();
        tick(model, trace.get(), timestamp);
        CreditLinkSnapshot snapshot = read_snapshot(model);
        if (snapshot.input_accepted) {
            ++next_message;
        }
        run.cycle_snapshots.push_back(snapshot);
        for (std::size_t vc = 0; vc < kCreditLinkVirtualChannels; ++vc) {
            const std::size_t consumed =
                snapshot.grant_valid && snapshot.grant_virtual_channel == vc ? 1 : 0;
            const auto credit_delta = static_cast<std::ptrdiff_t>(snapshot.available_credits[vc]) -
                                      static_cast<std::ptrdiff_t>(previous_credits[vc]);
            const auto returned_signed = credit_delta + static_cast<std::ptrdiff_t>(consumed);
            if (returned_signed < 0) {
                throw std::runtime_error("RTL credit counter changed without a legal grant");
            }
            const std::size_t returned = static_cast<std::size_t>(returned_signed);
            total_credits_consumed += consumed;
            total_credits_returned += returned;
            credits_consumed += measure ? consumed : 0;
            credits_returned += measure ? returned : 0;
        }
        previous_credits = snapshot.available_credits;
        if (!measure) {
            return;
        }
        ++run.window_result.observables.elapsed_cycles;
        grants += snapshot.grant_valid ? 1U : 0U;
        link_active_cycles += snapshot.link_pipeline_occupancy != 0 ? 1U : 0U;
        maximum_receive = std::max(maximum_receive, snapshot.receive_buffer_occupancy_flits);
        for (std::size_t vc = 0; vc < kCreditLinkVirtualChannels; ++vc) {
            maximum_queues[vc] = std::max(maximum_queues[vc], snapshot.queue_occupancy_flits[vc]);
        }
        if (snapshot.completion_valid) {
            run.window_result.observables.completion_cycles.push_back(
                run.window_result.observables.elapsed_cycles);
        }
    };

    for (std::size_t cycle = 0; cycle < request.warm_up_cycles; ++cycle) {
        if (timed_out()) {
            fail_timeout();
            if (trace != nullptr) {
                trace->close();
            }
            return run;
        }
        execute_cycle(request.replay_arrivals_during_warmup, false);
    }
    const CreditLinkSnapshot measurement_baseline = read_snapshot(model);
    run.measurement_boundary = measurement_baseline;
    maximum_queues = measurement_baseline.queue_occupancy_flits;
    maximum_receive = measurement_baseline.receive_buffer_occupancy_flits;
    for (std::size_t cycle = 0; cycle < request.measurement_cycles; ++cycle) {
        if (timed_out()) {
            fail_timeout();
            if (trace != nullptr) {
                trace->close();
            }
            return run;
        }
        execute_cycle(true, true);
    }
    run.window_result.terminal_phase = Core::CycleWindowPhase::Drain;
    std::size_t drain_cycles = 0;
    while (drain_cycles < request.drain_cycle_limit) {
        if (timed_out()) {
            fail_timeout();
            if (trace != nullptr) {
                trace->close();
            }
            return run;
        }
        const CreditLinkSnapshot before = read_snapshot(model);
        const bool empty =
            next_message == messages.size() && before.delivered_bytes == before.accepted_bytes &&
            before.link_pipeline_occupancy == 0 && before.receive_buffer_occupancy_flits == 0 &&
            std::all_of(before.queue_occupancy_flits.begin(), before.queue_occupancy_flits.end(),
                        [](const std::size_t count) { return count == 0; });
        if (empty) {
            break;
        }
        execute_cycle(request.replay_arrivals_during_warmup, true);
        ++drain_cycles;
    }

    if (trace != nullptr) {
        trace->close();
    }
    const CreditLinkSnapshot final_snapshot = read_snapshot(model);
    const bool completed = next_message == messages.size() &&
                           final_snapshot.delivered_bytes == final_snapshot.accepted_bytes &&
                           final_snapshot.link_pipeline_occupancy == 0 &&
                           final_snapshot.receive_buffer_occupancy_flits == 0;
    run.backend_result.completed = completed;
    run.backend_result.finish_time_ps =
        request.boundary.boundary_time_ps + (final_snapshot.cycle * request.clock_period_ps);
    run.backend_result.completed_bytes = final_snapshot.delivered_bytes;
    run.backend_result.consumed_credits = total_credits_consumed;
    run.backend_result.returned_credits = total_credits_returned;
    run.window_result.observables.accepted_bytes =
        final_snapshot.accepted_bytes - measurement_baseline.accepted_bytes;
    run.window_result.observables.delivered_bytes =
        final_snapshot.delivered_bytes - measurement_baseline.delivered_bytes;
    run.window_result.observables.max_queue_occupancy_flits = maximum_queues;
    run.window_result.observables.arbitration_grant_count = grants;
    run.window_result.observables.link_active_cycles = link_active_cycles;
    run.window_result.observables.max_receive_buffer_occupancy_flits = maximum_receive;
    run.window_result.observables.credits_consumed = credits_consumed;
    run.window_result.observables.credits_returned = credits_returned;
    run.window_result.observables.flow_control_stall_cycles =
        final_snapshot.flow_control_stall_cycles - measurement_baseline.flow_control_stall_cycles;
    run.window_result.terminal_phase =
        completed ? Core::CycleWindowPhase::Complete : Core::CycleWindowPhase::Drain;
    run.window_result.sensitivity.evaluated_variant_count = 1;
    const std::size_t completion = run.window_result.observables.completion_cycles.empty()
                                       ? run.window_result.observables.elapsed_cycles
                                       : run.window_result.observables.completion_cycles.back();
    run.window_result.sensitivity.minimum_completion_cycle = completion;
    run.window_result.sensitivity.maximum_completion_cycle = completion;
    run.window_result.sensitivity.minimum_delivered_bytes =
        run.window_result.observables.delivered_bytes;
    run.window_result.sensitivity.maximum_delivered_bytes =
        run.window_result.observables.delivered_bytes;
    run.window_result.common_observables_digest = observables_digest(run.window_result.observables);
    if (!completed) {
        run.window_result.result.status = Core::ResultStatus::Failed;
        run.window_result.result.errors.push_back(
            {Core::ErrorCategory::InternalFailure, "CYCLE_DRAIN_LIMIT_EXCEEDED",
             "RTL state did not drain within the declared cycle limit", "drain_cycle_limit",
             false});
    }
    return run;
}

Core::CycleWindowResult VerilatorCreditLinkBackend::run_initial_state_sensitivity(
    const Core::CycleWindowRequest &request, const std::vector<CreditLinkInput> &messages) const {
    Core::CycleWindowResult result;
    result.window_id = request.window_id;
    result.toolchain = toolchain_identity();
    result.result = Core::validate_cycle_window_request(request, true);
    if (!result.result.succeeded()) {
        return result;
    }
    if (request.boundary.recoverability != Core::BoundaryRecoverability::Bounded ||
        request.boundary.sensitivity_variant_count != kCreditLinkVirtualChannels) {
        result.result = Core::contract_fail_closed(
            Core::ErrorCategory::ContractViolation, "CYCLE_SENSITIVITY_SCOPE_UNSUPPORTED",
            "v1 sensitivity supports exactly the two legal round-robin cursor states",
            "boundary.sensitivity_variant_count");
        return result;
    }

    std::vector<VerilatorCreditLinkRun> variants;
    const auto sensitivity_deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(request.timeout_ms);
    for (std::size_t cursor = 0; cursor < kCreditLinkVirtualChannels; ++cursor) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= sensitivity_deadline) {
            result.result = Core::contract_fail_closed(
                Core::ErrorCategory::DependencyUnavailable, "CYCLE_EXECUTION_TIMEOUT",
                "RTL initial-state sensitivity exceeded the declared wall-clock deadline",
                "timeout_ms", true);
            return result;
        }
        Core::CycleWindowRequest variant_request = request;
        variant_request.window_id = request.window_id + "::rr" + std::to_string(cursor);
        variant_request.boundary.recoverability = Core::BoundaryRecoverability::Exact;
        variant_request.boundary.sensitivity_variant_count = 1;
        variant_request.boundary.round_robin_next_vc = cursor;
        variant_request.capture_waveform = false;
        variant_request.timeout_ms = std::max<std::uint64_t>(
            1, static_cast<std::uint64_t>(
                   std::chrono::duration_cast<std::chrono::milliseconds>(sensitivity_deadline - now)
                       .count()));
        variants.push_back(run(variant_request, messages));
        if (!variants.back().window_result.result.succeeded()) {
            return variants.back().window_result;
        }
    }

    result.result = Core::contract_success();
    result.terminal_phase = Core::CycleWindowPhase::Complete;
    result.observables = variants.front().window_result.observables;
    result.sensitivity.evaluated_variant_count = variants.size();
    result.sensitivity.minimum_completion_cycle =
        std::min(variants[0].window_result.sensitivity.minimum_completion_cycle,
                 variants[1].window_result.sensitivity.minimum_completion_cycle);
    result.sensitivity.maximum_completion_cycle =
        std::max(variants[0].window_result.sensitivity.maximum_completion_cycle,
                 variants[1].window_result.sensitivity.maximum_completion_cycle);
    result.sensitivity.minimum_delivered_bytes =
        std::min(variants[0].window_result.observables.delivered_bytes,
                 variants[1].window_result.observables.delivered_bytes);
    result.sensitivity.maximum_delivered_bytes =
        std::max(variants[0].window_result.observables.delivered_bytes,
                 variants[1].window_result.observables.delivered_bytes);
    result.common_observables_digest = observables_digest(result.observables);
    return result;
}

std::string VerilatorCreditLinkFabricModule::module_id() const {
    return "verilator_credit_link_cycle";
}

void VerilatorCreditLinkFabricModule::set_refinement_input(RefinementInput input) {
    refinement_input_ = std::move(input);
}

FabricDomainKind VerilatorCreditLinkFabricModule::module_kind() const {
    return FabricDomainKind::ScaleUp;
}

FidelityLevel VerilatorCreditLinkFabricModule::fidelity_level() const {
    return FidelityLevel::Cycle;
}

void VerilatorCreditLinkFabricModule::load_domain_spec(const DomainSpec &domain_spec,
                                                       const ModuleBindingSpec &binding_spec,
                                                       const TopologySpec &topology_spec) {
    domain_spec_ = domain_spec;
    binding_spec_ = binding_spec;
    topology_spec_ = topology_spec;
    stats_.module_id = module_id();
    stats_.module_kind = "scale_up";
    stats_.fidelity_level = "cycle";
}

bool VerilatorCreditLinkFabricModule::validate_domain_spec(std::string &reason) const {
    if (domain_spec_.domain_id.empty()) {
        reason = "domain_id is required";
        return false;
    }
    if (domain_spec_.domain_type != FabricDomainKind::ScaleUp) {
        reason = "the v1 RTL credit-link backend supports S6 scale-up hotspots only";
        return false;
    }
    if (domain_spec_.member_devices.size() != 2) {
        reason = "the v1 RTL credit-link backend requires exactly two endpoints";
        return false;
    }
    if (topology_spec_.topology_name != "single_credit_link_hotspot") {
        reason = "the v1 RTL backend requires topology_name=single_credit_link_hotspot";
        return false;
    }
    const std::string &left = domain_spec_.member_devices[0];
    const std::string &right = domain_spec_.member_devices[1];
    const auto supported_link = [&](const LinkSpec &link) {
        return link.domain_id == domain_spec_.domain_id &&
               ((link.src_device == left && link.dst_device == right) ||
                (link.src_device == right && link.dst_device == left));
    };
    if (std::count_if(topology_spec_.links.begin(), topology_spec_.links.end(), supported_link) !=
        1) {
        reason = "the v1 RTL backend requires exactly one directed link between its endpoints";
        return false;
    }
    if (binding_spec_.module_name != module_id()) {
        reason = "module binding must select verilator_credit_link_cycle";
        return false;
    }
    reason.clear();
    return true;
}

FabricCapabilities VerilatorCreditLinkFabricModule::capabilities() const {
    return {{"single_credit_link_hotspot"}, {"credit_based"}, {"fail_closed"}};
}

TransferPlan VerilatorCreditLinkFabricModule::plan_transfer(const TransferRequest &request) {
    TransferPlan plan;
    plan.plan_id = request.phase_id + "::verilator-cycle-plan";
    plan.domain_id = domain_spec_.domain_id;
    plan.module_binding = module_id();
    const std::size_t flits =
        (request.message_bytes + kCreditLinkFlitBytes - 1) / kCreditLinkFlitBytes;
    plan.estimated_duration_ps = static_cast<SimTime>(
        (flits * kCreditLinkServiceCycles + kCreditLinkPipelineStages + 4) * 1000);
    return plan;
}

TransferResult VerilatorCreditLinkFabricModule::execute_transfer(const TransferRequest &request,
                                                                 const ExecutionContext &context) {
    std::string reason;
    if (!validate_domain_spec(reason)) {
        throw std::invalid_argument(reason);
    }
    if (request.message_bytes == 0) {
        throw std::invalid_argument("Cycle transfer message_bytes must be nonzero");
    }
    const auto endpoint_in_domain = [&](const std::string &endpoint) {
        return std::find(domain_spec_.member_devices.begin(), domain_spec_.member_devices.end(),
                         endpoint) != domain_spec_.member_devices.end();
    };
    if (request.src_endpoints.size() != 1 || request.dst_endpoints.size() != 1 ||
        request.src_endpoints.front() == request.dst_endpoints.front() ||
        !endpoint_in_domain(request.src_endpoints.front()) ||
        !endpoint_in_domain(request.dst_endpoints.front()) || request.participant_count != 2 ||
        request.collective_type != "point_to_point") {
        throw std::invalid_argument(
            "v1 RTL refinement requires one directed point-to-point flow across exactly two "
            "domain endpoints");
    }
    if (!refinement_input_.has_value()) {
        throw std::runtime_error(
            "S6 Cycle backend requires an explicit S7/DES-exported refinement input");
    }
    RefinementInput refinement = std::move(*refinement_input_);
    refinement_input_.reset();
    Core::CycleWindowRequest &window = refinement.window;
    std::vector<CreditLinkInput> &messages = refinement.messages;
    std::size_t remaining = request.message_bytes;
    std::size_t expected_credit_transfers = 0;
    for (const auto &message : messages) {
        if (message.message_bytes > remaining) {
            throw std::invalid_argument("S7/DES refinement messages exceed transfer bytes");
        }
        remaining -= message.message_bytes;
        expected_credit_transfers +=
            (message.message_bytes + kCreditLinkFlitBytes - 1) / kCreditLinkFlitBytes;
    }
    if (remaining != 0 || window.boundary.total_bytes != request.message_bytes ||
        window.boundary.transfer_id != request.phase_id ||
        window.boundary.flow_id != request.phase_id ||
        window.boundary.des_committed_event_digest.empty()) {
        throw std::invalid_argument(
            "S7/DES refinement input identity or byte conservation does not match transfer");
    }
    const SimTime start_time = std::max(context.logical_time_ps, next_available_time_ps_);
    if (window.boundary.boundary_time_ps != start_time) {
        throw std::invalid_argument(
            "S7/DES refinement boundary time must equal the Cycle hotspot start time");
    }

    Core::ExternalBackendRequest backend_request;
    backend_request.request_schema = Core::kCycleWindowSchemaVersion;
    backend_request.result_schema = kWindowResultSchema;
    backend_request.backend_id = "verilator-credit-link";
    backend_request.required_backend_version = TILESIM_VERILATOR_PACKAGE_REVISION;
    backend_request.run_id = window.boundary.run_id;
    backend_request.attempt_id = window.boundary.attempt_id;
    backend_request.object_id = window.boundary.flow_id;
    backend_request.phase_id = "cycle_window";
    backend_request.start_time_ps = window.boundary.boundary_time_ps;
    backend_request.input_bytes = request.message_bytes;
    backend_request.input_credits = expected_credit_transfers;
    backend_request.timeout_ms = window.timeout_ms;
    const Core::ContractResult backend_request_contract = Core::validate_external_backend_request(
        VerilatorCreditLinkBackend::descriptor(), backend_request);
    if (!backend_request_contract.succeeded()) {
        throw std::runtime_error("S6 external backend request failed closed: " +
                                 backend_request_contract.errors.front().code);
    }

    const auto cycle_run = VerilatorCreditLinkBackend().run(window, messages);
    if (!cycle_run.window_result.result.succeeded() ||
        cycle_run.window_result.terminal_phase != Core::CycleWindowPhase::Complete) {
        const std::string code = cycle_run.window_result.result.errors.empty()
                                     ? "CYCLE_BACKEND_INCOMPLETE"
                                     : cycle_run.window_result.result.errors.front().code;
        throw std::runtime_error("S6 Cycle backend failed closed: " + code);
    }
    const Core::ContractResult backend_result_contract = Core::validate_external_backend_result(
        VerilatorCreditLinkBackend::descriptor(), backend_request, cycle_run.backend_result);
    if (!backend_result_contract.succeeded()) {
        const auto &errors = backend_result_contract.errors;
        throw std::runtime_error("S6 external backend boundary failed closed: " +
                                 errors.front().code);
    }

    TransferResult result;
    result.start_time_ps = start_time;
    result.finish_time_ps = cycle_run.backend_result.finish_time_ps;
    result.serialization_delay_ps = result.finish_time_ps - result.start_time_ps;
    result.service_busy_time_ps = result.serialization_delay_ps;
    result.has_service_busy_time = true;
    result.resource_usage["cycle_count"] =
        static_cast<double>(cycle_run.window_result.observables.elapsed_cycles);
    result.resource_usage["accepted_bytes"] = static_cast<double>(request.message_bytes);
    result.resource_usage["delivered_bytes"] =
        static_cast<double>(cycle_run.backend_result.completed_bytes);
    result.resource_usage["arbitration_grants"] =
        static_cast<double>(cycle_run.window_result.observables.arbitration_grant_count);
    result.resource_usage["credits_consumed"] =
        static_cast<double>(cycle_run.window_result.observables.credits_consumed);
    result.resource_usage["credits_returned"] =
        static_cast<double>(cycle_run.window_result.observables.credits_returned);
    result.flow_control_stall_count = cycle_run.window_result.observables.flow_control_stall_cycles;
    next_available_time_ps_ = result.finish_time_ps;
    stats_.total_bytes += static_cast<std::uint64_t>(request.message_bytes);
    stats_.total_runtime_us += static_cast<double>(result.serialization_delay_ps) / 1e6;
    ++stats_.transfers_executed;
    return result;
}

void VerilatorCreditLinkFabricModule::reserve_resources(const Reservation &reservation) {
    next_available_time_ps_ = std::max(next_available_time_ps_, reservation.finish_time_ps);
}

void VerilatorCreditLinkFabricModule::release_resources(const Reservation &reservation) {
    if (reservation.finish_time_ps >= next_available_time_ps_) {
        next_available_time_ps_ = reservation.finish_time_ps;
    }
}

ModuleStats VerilatorCreditLinkFabricModule::collect_stats() const {
    return stats_;
}

std::string VerilatorCreditLinkFabricModule::export_debug_state() const {
    std::ostringstream output;
    const auto toolchain = VerilatorCreditLinkBackend::toolchain_identity();
    output << "module=" << module_id() << ",backend=" << toolchain.backend_name
           << ",version=" << toolchain.backend_version
           << ",rtl_sha256=" << toolchain.rtl_source_hash
           << ",build_manifest_sha256=" << toolchain.build_manifest_hash
           << ",next_available_time_ps=" << next_available_time_ps_;
    return output.str();
}

// Live RTL resource: DES owns global time; the persistent hardware instance owns
// queues, arbitration, pipeline, credits and downstream consumption. No completed
// DES history is replayed or overwritten by this backend.
namespace {
class LiveCreditLink final : public IFabricModule {
    struct Bank {
        std::unique_ptr<VerilatedContext> context;
        std::unique_ptr<Vtilesim_credit_link> rtl;
        std::uint64_t timestamp = 0;
        Bank() {
            context = std::make_unique<VerilatedContext>();
            context->threads(1);
            rtl = std::make_unique<Vtilesim_credit_link>(context.get());
            rtl->rst_n = 0;
            rtl->reset_rr_next = 0;
            drive_input(*rtl, nullptr, false);
            tick(*rtl, nullptr, timestamp);
            rtl->rst_n = 1;
        }
    };
    struct Pending {
        TransferRequest request;
        SimTime release = 0, blocked_since = 0, blocked_total = 0;
        uint64_t issued = 0, delivered = 0, pressure_intervals = 0;
        size_t direction = 0, vc = 0;
        bool blocked = false;
        std::vector<FabricExecutionEvent> waits;
    };
    DomainSpec domain_;
    ModuleBindingSpec binding_;
    TopologySpec topology_;
    ModuleStats stats_;
    std::vector<std::unique_ptr<Bank>> banks_;
    std::map<std::string, Pending> pending_;
    std::map<uint64_t, std::pair<std::string, uint64_t>> messages_;
    std::set<std::string> seen_;
    uint64_t period_ = 0, epoch_ = 0, message_ = 0, steps_ = 0, grants_ = 0, total_ = 0;
    uint64_t pressure_limit_ = 64, pressure_intervals_started_ = 0, peak_pressure_intervals_ = 0;
    std::optional<SimTime> wake_;
    SimTime cursor_ = 0;
    uint64_t number(const std::string &key) const {
        const auto it = binding_.override_params.find(key);
        if (it == binding_.override_params.end() || it->second.empty() ||
            it->second.find_first_not_of("0123456789") != std::string::npos)
            throw std::runtime_error("LIVE_RTL_INTEGER_REQUIRED:" + key);
        return std::stoull(it->second);
    }
    std::string link(const Pending &p) const {
        return p.request.src_endpoints.front() + "->" + p.request.dst_endpoints.front();
    }
    bool active() const {
        if (!pending_.empty())
            return true;
        for (const auto &bank : banks_) {
            const auto s = read_snapshot(*bank->rtl);
            if (s.link_pipeline_occupancy || s.receive_buffer_occupancy_flits ||
                s.downstream_remaining_service_cycles || !all_zero(s.queue_occupancy_flits) ||
                s.available_credits != std::vector<size_t>{4, 4})
                return true;
        }
        return false;
    }
    void pressure(Pending &p, bool value, SimTime now, FabricAsyncUpdate &out) {
        if (p.blocked == value)
            return;
        // Reject before emitting a callback beyond the host's reserved interval budget.
        if (value) {
            if (p.pressure_intervals >= pressure_limit_)
                throw std::runtime_error("LIVE_RTL_PRESSURE_INTERVAL_LIMIT_EXCEEDED:" +
                                         p.request.phase_id);
            ++p.pressure_intervals;
            ++pressure_intervals_started_;
            peak_pressure_intervals_ = std::max(peak_pressure_intervals_, p.pressure_intervals);
        }
        p.blocked = value;
        if (value)
            p.blocked_since = now;
        else
            p.blocked_total += now - p.blocked_since;
        p.waits.push_back({value ? FabricEventKind::CreditWait : FabricEventKind::Dequeue,
                           p.request.phase_id, link(p), "rtl-credit", now, 0});
        out.pressure_changes.emplace_back(p.request.phase_id, value);
    }
    void next(FabricAsyncUpdate &out, SimTime now) {
        wake_.reset();
        if (active()) {
            if (now > UINT64_MAX - period_)
                throw std::runtime_error("LIVE_RTL_TIME_OVERFLOW");
            wake_ = now + period_;
        }
        out.progress.wake_ps = wake_;
        out.progress.epoch = ++epoch_;
    }

  public:
    std::string module_id() const override {
        return "verilator_credit_link_online_cycle";
    }
    FabricDomainKind module_kind() const override {
        return FabricDomainKind::ScaleUp;
    }
    FidelityLevel fidelity_level() const override {
        return FidelityLevel::Cycle;
    }
    bool async_enabled() const override {
        return true;
    }
    void load_domain_spec(const DomainSpec &d, const ModuleBindingSpec &b,
                          const TopologySpec &t) override {
        if (!banks_.empty())
            throw std::runtime_error("LIVE_RTL_REBIND_REJECTED");
        domain_ = d;
        binding_ = b;
        topology_ = t;
        period_ = number("cycle_period_ps");
        if (binding_.override_params.count("max_pressure_intervals_per_transfer")) {
            const auto &value = binding_.override_params.at("max_pressure_intervals_per_transfer");
            if (value.size() > 4)
                throw std::runtime_error("LIVE_RTL_PRESSURE_INTERVAL_LIMIT_INVALID");
            pressure_limit_ = number("max_pressure_intervals_per_transfer");
            if (!pressure_limit_ || pressure_limit_ > 4096)
                throw std::runtime_error("LIVE_RTL_PRESSURE_INTERVAL_LIMIT_INVALID");
        }
        stats_.module_id = module_id();
        stats_.module_kind = "scale_up";
        stats_.fidelity_level = "cycle";
    }
    bool validate_domain_spec(std::string &reason) const override {
        reason = "LIVE_RTL_DOMAIN_UNSUPPORTED";
        if (domain_.domain_type != module_kind() || binding_.module_name != module_id() ||
            domain_.member_devices.size() != 2 ||
            domain_.member_devices[0] == domain_.member_devices[1] || period_ < 1 ||
            period_ > 1000000)
            return false;
        size_t count = 0;
        for (const auto &edge : topology_.links)
            if (edge.domain_id == domain_.domain_id) {
                if (std::find(domain_.member_devices.begin(), domain_.member_devices.end(),
                              edge.src_device) == domain_.member_devices.end() ||
                    std::find(domain_.member_devices.begin(), domain_.member_devices.end(),
                              edge.dst_device) == domain_.member_devices.end() ||
                    edge.src_device == edge.dst_device ||
                    std::fabs(edge.bandwidth_gbps - 128000.0 / static_cast<double>(period_)) >
                        1e-9 ||
                    std::fabs(edge.latency_us - 2.0 * static_cast<double>(period_) / 1000000.0) >
                        1e-12)
                    return false;
                ++count;
            }
        if (count != 1)
            return false;
        reason.clear();
        return true;
    }
    FabricCapabilities capabilities() const override {
        return {{"two_endpoint_full_duplex_rtl_credit_unit"},
                {"live_cycle_state"},
                {"no_timing_fallback"}};
    }
    std::string preflight_transfer(const TransferRequest &r) const override {
        if (r.phase_id.empty() || r.src_endpoints.size() != 1 || r.dst_endpoints.size() != 1 ||
            r.src_endpoints == r.dst_endpoints || !r.message_bytes || r.message_bytes > 65536)
            return "LIVE_RTL_UNICAST_SCOPE";
        for (const auto &id : {r.src_endpoints.front(), r.dst_endpoints.front()})
            if (std::find(domain_.member_devices.begin(), domain_.member_devices.end(), id) ==
                domain_.member_devices.end())
                return "LIVE_RTL_ENDPOINT_SCOPE";
        return {};
    }
    TransferPlan plan_transfer(const TransferRequest &r) override {
        return {r.phase_id + "::live-rtl", domain_.domain_id, module_id(), 0};
    }
    TransferResult execute_transfer(const TransferRequest &, const ExecutionContext &) override {
        throw std::runtime_error("LIVE_RTL_GLOBAL_DES_REQUIRED");
    }
    FabricAsyncUpdate submit_async(const TransferRequest &r, SimTime now) override {
        const auto error = preflight_transfer(r);
        if (!error.empty())
            throw std::runtime_error(error);
        std::string reason;
        if (!validate_domain_spec(reason))
            throw std::runtime_error(reason);
        if (now < cursor_ || !seen_.insert(r.phase_id).second || pending_.size() >= 128 ||
            total_ + r.message_bytes > 4194304)
            throw std::runtime_error("LIVE_RTL_SUBMISSION_BUDGET_OR_ORDER");
        if (banks_.empty())
            for (unsigned i = 0; i < 2; ++i)
                banks_.push_back(std::make_unique<Bank>());
        Pending p;
        p.request = r;
        p.release = now;
        p.direction = r.src_endpoints.front() == domain_.member_devices.front() ? 0 : 1;
        p.vc = seen_.size() % 2;
        total_ += r.message_bytes;
        pending_.emplace(r.phase_id, std::move(p));
        FabricAsyncUpdate out;
        if (!wake_)
            wake_ = now + (period_ - (now % period_));
        out.progress.wake_ps = wake_;
        out.progress.epoch = ++epoch_;
        return out;
    }
    FabricAsyncUpdate advance_async(uint64_t expected, SimTime now) override {
        FabricAsyncUpdate out;
        if (expected != epoch_) {
            out.progress.stale = true;
            out.progress.epoch = epoch_;
            return out;
        }
        if (!wake_ || *wake_ != now || now < cursor_ || ++steps_ > 1000000)
            throw std::runtime_error("LIVE_RTL_SERVICE_BUDGET_OR_ORDER");
        cursor_ = now;
        for (size_t direction = 0; direction < banks_.size(); ++direction) {
            auto &bank = *banks_[direction];
            Pending *selected = nullptr;
            std::string selected_id;
            // Choose the oldest eligible flow; each RTL VC queue owns at most one
            // segment. Arbitration and credit readiness are decided by RTL.
            for (auto &[id, p] : pending_)
                if (p.direction == direction && p.issued < p.request.message_bytes) {
                    CreditLinkInput candidate{true, p.vc, message_ + 1,
                                              static_cast<size_t>(std::min<uint64_t>(
                                                  64, p.request.message_bytes - p.issued)),
                                              0};
                    drive_input(*bank.rtl, &candidate, true);
                    bank.rtl->clk = 0;
                    bank.rtl->eval();
                    if (bank.rtl->in_ready &&
                        (!selected || std::make_pair(p.release, id) <
                                          std::make_pair(selected->release, selected_id))) {
                        selected = &p;
                        selected_id = id;
                    }
                }
            CreditLinkInput input;
            if (selected)
                input = {true, selected->vc, message_ + 1,
                         static_cast<size_t>(std::min<uint64_t>(
                             64, selected->request.message_bytes - selected->issued)),
                         0};
            drive_input(*bank.rtl, selected ? &input : nullptr, true);
            tick(*bank.rtl, nullptr, bank.timestamp);
            const auto snapshot = read_snapshot(*bank.rtl);
            if (selected && snapshot.input_accepted) {
                selected->issued += input.message_bytes;
                messages_.emplace(++message_, std::make_pair(selected_id, input.message_bytes));
            }
            if (snapshot.grant_valid)
                ++grants_;
            for (auto &[_, p] : pending_)
                if (p.direction == direction)
                    pressure(p,
                             p.issued < p.request.message_bytes &&
                                 (&p != selected || !snapshot.input_accepted),
                             now, out);
            if (snapshot.completion_valid) {
                const auto found = messages_.find(snapshot.completion_message_id);
                if (found == messages_.end())
                    throw std::runtime_error("LIVE_RTL_COMPLETION_IDENTITY");
                pending_.at(found->second.first).delivered += found->second.second;
                messages_.erase(found);
            }
        }
        for (auto it = pending_.begin(); it != pending_.end();) {
            auto &p = it->second;
            if (p.delivered != p.request.message_bytes) {
                ++it;
                continue;
            }
            pressure(p, false, now, out);
            TransferResult result;
            result.start_time_ps = p.release;
            result.finish_time_ps = now;
            result.backpressure_delay_ps = p.blocked_total;
            result.elapsed_time_includes_queue_delay = true;
            result.actual_path = {p.request.src_endpoints.front(), p.request.dst_endpoints.front()};
            result.link_endpoints[link(p)] = {result.actual_path.front(),
                                              result.actual_path.back()};
            result.execution_events = std::move(p.waits);
            result.execution_events.push_back({FabricEventKind::RouteSelected, p.request.phase_id,
                                               link(p), "rtl-credit", p.release, 0});
            result.execution_events.push_back({FabricEventKind::TransferComplete,
                                               p.request.phase_id, link(p), "rtl-credit", now, 0});
            std::stable_sort(result.execution_events.begin(), result.execution_events.end(),
                             [](const auto &a, const auto &b) { return a.time_ps < b.time_ps; });
            result.resource_usage = {{"rtl_cycle_period_ps", double(period_)},
                                     {"rtl_payload_bytes", double(p.delivered)}};
            out.completed.emplace_back(it->first, std::move(result));
            out.progress.completed.push_back(it->first);
            ++stats_.transfers_executed;
            stats_.total_bytes += static_cast<std::uint64_t>(p.delivered);
            stats_.total_runtime_us += static_cast<double>(now - p.release) / 1000000.0;
            it = pending_.erase(it);
        }
        next(out, now);
        return out;
    }
    void reserve_resources(const Reservation &) override {
        throw std::runtime_error("LIVE_RTL_ASYNC_RESERVATION_REQUIRED");
    }
    void release_resources(const Reservation &) override {
        throw std::runtime_error("LIVE_RTL_ASYNC_RESERVATION_REQUIRED");
    }
    void validate_execution_complete() const override {
        if (active() || !messages_.empty() || wake_)
            throw std::runtime_error("LIVE_RTL_NOT_DRAINED");
    }
    ModuleStats collect_stats() const override {
        return stats_;
    }
    std::string async_evidence_json() const override {
        std::ostringstream out;
        out << "{\"backend\":\"live_verilator_rtl\",\"cycle_period_ps\":" << period_
            << ",\"service_steps\":" << steps_ << ",\"arbitration_grants\":" << grants_
            << ",\"payload_bytes\":" << total_
            << ",\"completed_transfers\":" << stats_.transfers_executed
            << ",\"max_pressure_intervals_per_transfer\":" << pressure_limit_
            << ",\"pressure_intervals_started\":" << pressure_intervals_started_
            << ",\"peak_pressure_intervals_per_transfer\":" << peak_pressure_intervals_
            << ",\"pending_flows\":" << pending_.size()
            << ",\"timing_calibrated\":false,\"scope\":\"fixed_credit_link_unit\"}";
        return out.str();
    }
    std::string export_debug_state() const override {
        return async_evidence_json();
    }
};
} // namespace
void register_live_credit_link_module() {
    auto &registry = FabricRegistry::instance();
    if (!registry.has_factory("verilator_credit_link_online_cycle"))
        registry.register_factory("verilator_credit_link_online_cycle",
                                  [] { return std::make_unique<LiveCreditLink>(); });
}

} // namespace Fabric
} // namespace TileSim
