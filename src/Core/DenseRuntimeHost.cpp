#include "DenseRuntimePlan.h"
#include "DenseRuntimeSnapshot.h"
#include "DenseRuntimeReport.h"

#include "Core/AttentionWindow.h"
#include "Core/CalibrationProfileJson.h"
#include "Core/DenseModelExecution.h"
#include "Core/DeviceCommandProgram.h"
#include "Core/LogicalHostWork.h"
#include "Core/RunnerEnvelope.h"
#include "Core/DesCommitStream.h"
#include "Core/ExecutionPartitionProgram.h"
#include "Core/LayerAdapters.h"
#include "Core/PublishedPrefixIndex.h"
#include "Core/RuntimeBatchLowering.h"
#include "Core/TextSupport.h"
#include "Core/TileLangModelExecution.h"
#include "Core/TraceIterationEvents.h"
#include "Core/TraceResourceEvents.h"
#include "S6_Fabric/FlowDesFabricModule.h"
#include "S6_Fabric/SueSystemCFabricModule.h"
#include "S6_Fabric/SueFabricModule.h"
#include "S6_Fabric/NativeOnlineFabricModule.h"
#include "Core/Sha256.h"
#include <algorithm>
#include <any>
#include <cmath>
#include <deque>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <limits>
#include <numeric>
#include <set>
#include <sstream>
#include <stdexcept>
#include <tuple>
#include <unistd.h>

namespace TileSim::Core {
namespace {
SimulationEventIngressRecord event(const std::string &id, const std::string &subject,
                                   const std::string &kind, uint64_t time,
                                   StableSimulationBoundary boundary, SimulationEventOrigin origin,
                                   const std::string &cause = "") {
    SimulationEventIngressRecord r;
    r.boundary = boundary;
    r.origin = origin;
    r.event.header.contract_kind = "simulation_event";
    r.event.header.object_id = id;
    r.event.event_id = id;
    r.event.subject_id = subject;
    r.event.event_kind = kind;
    r.event.event_time_ps = time;
    if (!cause.empty())
        r.event.dependency_event_ids = {cause};
    return r;
}

void copy_profile_lineage(const Fabric::TransferResult &result, Fabric::ExecutionRecord &record) {
    record.profile_id = result.profile_id;
    record.profile_selection = result.profile_selection;
    record.profile_asset_id = result.profile_asset_id;
    record.profile_asset_sha256 = result.profile_asset_sha256;
    record.profile_source_id = result.profile_source_id;
    record.profile_generation_path = result.profile_generation_path;
    record.profile_source_mode = result.profile_source_mode;
    record.profile_calibration_level = result.profile_calibration_level;
    record.profile_claim_scope = result.profile_claim_scope;
    record.profile_queueing_delay_ps = result.profile_queueing_delay_ps;
    record.propagation_delay_ps = result.propagation_delay_ps;
    record.service_delay_ps = result.service_delay_ps;
    record.completion_delay_ps = result.completion_delay_ps;
    record.backpressure_delay_ps = result.backpressure_delay_ps;
    if (result.profile_id.empty())
        return;
    record.resource_annotations["network_profile_id"] = result.profile_id;
    record.resource_annotations["network_profile_selection"] = result.profile_selection;
    record.resource_annotations["network_profile_asset_id"] = result.profile_asset_id;
    record.resource_annotations["network_profile_asset_sha256"] = result.profile_asset_sha256;
    record.resource_annotations["network_profile_source_id"] = result.profile_source_id;
    record.resource_annotations["network_profile_generation_path"] = result.profile_generation_path;
    record.resource_annotations["network_profile_source_mode"] = result.profile_source_mode;
    record.resource_annotations["network_profile_calibration_level"] =
        result.profile_calibration_level;
    record.resource_annotations["network_profile_claim_scope"] = result.profile_claim_scope;
}
} // namespace

S7HostResult S7Host::execute_dense_runtime(const S7HostRequest &request,
                                           const S1RuntimeTrace &trace) const {
    using Boundary = StableSimulationBoundary;
    using Origin = SimulationEventOrigin;
    const auto &input = request.execution_request;
    const auto &p = trace.dense_execution;
    const auto &boundary_cost = trace.policy.request_boundary_cost;
    using DenseRuntime::checked;
    using DenseRuntime::BufferWait;
    using DenseRuntime::FabricWake;
    using DenseRuntime::FabricIntervention;
    DenseRuntime::Plan runtime_plan(request, trace, device_profile_);
    const auto &parallel_pd = runtime_plan.parallel_pd;
    const auto &joint_checkpoint = runtime_plan.joint_checkpoint;
    const auto &pd = runtime_plan.pd;
    const auto &multirank_pd = runtime_plan.multirank_pd;
    const auto &incremental = runtime_plan.incremental;
    const auto &online_return = runtime_plan.online_return;
    const auto &automatic_prefix = runtime_plan.automatic_prefix;
    const auto &swap_pressure = runtime_plan.swap_pressure;
    auto &participants = runtime_plan.participants;
    const auto &tp = runtime_plan.tp;
    auto &device_commands = runtime_plan.device_commands;
    const auto &host_work = runtime_plan.host_work;
    const auto &envelope = runtime_plan.envelope;
    auto &sources = runtime_plan.sources;
    auto &partition_program = runtime_plan.partition_program;
    auto &trace_iteration = runtime_plan.trace_iteration;
    auto &trace_kv = runtime_plan.trace_kv;
    auto &trace_network = runtime_plan.trace_network;
    const auto &device = runtime_plan.device;
    const auto &kv = runtime_plan.kv;
    const auto &kv_page_bytes_per_rank = runtime_plan.kv_page_bytes_per_rank;

    const auto phase_host_work = [&](Runtime::ModelCallPhase phase) -> const LogicalHostPhaseWork * {
        if (!host_work)
            return nullptr;
        if (phase == Runtime::ModelCallPhase::Mixed && !host_work->phases.empty())
            return &host_work->phases.begin()->second;
        const auto it = host_work->phases.find(phase == Runtime::ModelCallPhase::Prefill ?
                                               "prefill" : "decode");
        return it == host_work->phases.end() ? nullptr : &it->second;
    };
    // The call owns the pre-issue output count, even if completion has already
    // advanced the request. Do not count padded slots or the next token.
    const auto decode_context = [&](const auto &call) {
        uint64_t tokens = 0;
        for (const auto &id : call.request_ids) {
            if (!call.is_decode(id) || call.recompute) continue;
            tokens = host_work_sum(tokens, sources.at(id).prompt_tokens, 1);
            tokens = host_work_sum(tokens, call.token_begin.at(id), 1);
        }
        return tokens;
    };
    const auto return_cost = [&](const auto &call, const LogicalHostPhaseWork &work) {
        if (call.phase == Runtime::ModelCallPhase::Mixed) {
            uint64_t total = 0;
            for (const auto &[phase, cost] : host_work->phases) {
                uint64_t members = 0, rows = 0;
                for (const auto &id : call.request_ids) {
                    if (call.is_prefill(id) != (phase == "prefill")) continue;
                    ++members;
                    if (call.is_prefill(id)) rows += call.token_end.at(id) - call.token_begin.at(id);
                }
                total = host_work_sum(total, cost.return_base_ps, 1);
                total = host_work_sum(total, cost.return_per_member_ps, members);
                total = host_work_sum(total, cost.return_per_prefill_token_ps, rows);
            }
            return total;
        }
        auto ps = host_work_sum(work.return_base_ps, work.return_per_member_ps, call.request_ids.size());
        if (work.return_per_prefill_token_ps)
            for (const auto &id : call.request_ids) {
                if (!call.is_prefill(id) || call.token_end.at(id) < call.token_begin.at(id))
                    throw std::runtime_error("ONLINE_RETURN_EXPECTED_PREFILL_RANGE");
                ps = host_work_sum(ps, work.return_per_prefill_token_ps,
                                   call.token_end.at(id) - call.token_begin.at(id));
            }
        return ps;
    };
    // Advance once per actual call. Both the audit and DES read the same
    // charge. Rebuilds and prompt rows do not produce Decode pressure.
    uint64_t pair_units_left = 0;
    if (online_return && host_work->phases.count("decode"))
        pair_units_left = host_work->phases.at("decode").first_pair_units;
    std::map<std::string, uint64_t> shared_stalls;
    const auto account_decode = [&](const auto &call) {
        if (!pair_units_left || call.recompute) return;
        uint64_t members = 0;
        for (const auto &id : call.request_ids)
            members += call.is_decode(id);
        const auto units = host_work_sum(0, members, members);
        if (units < pair_units_left) {
            pair_units_left -= units;
            return;
        }
        const auto &w = host_work->phases.at("decode");
        const auto excess = units - pair_units_left;
        const auto cost = host_work_sum(w.shared_stall_ps, w.shared_stall_ps,
                                        excess / w.period_pair_units);
        shared_stalls.emplace(call.call_id, cost);
        pair_units_left = w.period_pair_units - excess % w.period_pair_units;
    };
    const auto total_return = [&](const auto &call, const LogicalHostPhaseWork &w) {
        const auto it = shared_stalls.find(call.call_id);
        auto ps = host_work_sum(return_cost(call, w), it == shared_stalls.end() ? 0 : it->second, 1);
        const auto phase = host_work->phases.find("decode");
        if (phase != host_work->phases.end() && phase->second.return_per_context_token_ps)
            ps = host_work_sum(ps, phase->second.return_per_context_token_ps, decode_context(call));
        return ps;
    };
    struct HostSubmission {
        uint64_t start_ps, ready_ps, logical_dispatch_ps, command_submit_ps;
        std::string logical_operation_id;
    };
    uint64_t host_available_ps = 0;
    struct PendingRunner { size_t event_index; uint64_t dispatch_start; };
    std::map<std::string, PendingRunner> pending_runner;
    uint64_t dispatch_available_ps = 0;
    std::map<std::string, HostSubmission> host_submissions;
    std::map<std::string, DeviceCommandIdentity> command_identities;
    std::set<DeviceCommandCoordinate> consumed_command_rules;
    std::set<PartitionWindowKey> consumed_partition_windows;
    S7Host coordinator(kv, device, std::move(runtime_plan.placement_profiles));
    const auto kv_placement = [&](const std::string &rank) {
        const auto found = p.device_placements.find(rank);
        if (found == p.device_placements.end())
            throw std::runtime_error("DENSE_PD_KV_PROFILE_REQUIRED");
        return Memory::KVPlacementRef{rank, rank, rank, found->second.profile_id};
    };

    Runtime::RuntimeMachineConfig config;
    config.max_active_requests = trace.policy.max_active_requests;
    config.max_batch_size = trace.policy.max_batch_size;
    // Reserve full request KV logically, with the same physical-page accounting.
    const uint64_t bytes_per_token =
        p.kv_group_token_bytes(tp, p.layers);
    config.kv_capacity_tokens =
        std::min(trace.policy.kv_capacity_tokens, runtime_plan.admission_capacity / bytes_per_token);
    if (p.parallel_plan.enabled()) {
        config.independent_execution_groups = true;
        config.max_inflight_calls_per_group = p.parallel_plan.max_inflight_microbatches;
        config.group_kv_capacity_tokens = parallel_group_token_capacities(p);
        uint64_t total = 0;
        for (const auto& [_,tokens] : config.group_kv_capacity_tokens) {
            if (!tokens || tokens > UINT64_MAX-total) throw std::runtime_error("PARALLEL_ADMISSION_CAPACITY_INVALID");
            total += tokens;
        }
        config.kv_capacity_tokens = std::min(trace.policy.kv_capacity_tokens, total);
    }
    config.kv_admission_watermark = trace.policy.kv_admission_watermark;
    config.chunked_prefill_tokens = attention_prefill_chunk_limit(
        trace.policy.chunked_prefill_tokens, p.attention_window_tokens);
    config.max_batch_tokens = trace.policy.max_batch_tokens;
    if (incremental) {
        const uint64_t block = trace.policy.kv_page_size_tokens;
        if (block > UINT64_MAX / bytes_per_token || block * bytes_per_token % runtime_plan.aggregate_kv_page_bytes)
            throw std::runtime_error("KV_BLOCK_NOT_PHYSICAL_PAGE_ALIGNED");
        config.incremental_block_tokens = block;
    }
    config.prefill_emits_first_token = true;
    config.prefill_decode_separation = pd;
    config.replay = trace.runtime_replay;
    std::function<uint64_t(const Runtime::RuntimeRequestInput &, uint64_t)> acquire_prefix,
        probe_prefix;
    if (automatic_prefix) {
        config.acquire_prefix = [&](const auto &a, uint64_t now) { return acquire_prefix(a, now); };
        config.probe_prefix = [&](const auto &a, uint64_t now) { return probe_prefix(a, now); };
    }
    Runtime::RuntimeStateMachine machine(runtime_plan.loaded.profile, config);
    S7HostResult output;
    auto &report = output.resource_semantic_report;
    auto &execution = output.execution_result;
    execution.has_dense_model_execution = true;
    execution.has_authoritative_resource_timeline = true;
    auto &runtime_events = execution.runtime_event_trace;
    runtime_events.trace_name = trace.trace_name;
    runtime_events.engine_type = trace.engine_type;
    runtime_events.engine_semantic_version = trace.engine_semantic_version;
    runtime_events.semantic_profile_applied = true;
    std::map<std::string, RuntimeInterruption> pending_recovery;
    uint64_t rank_loss_time = 0;
    uint64_t takeover_attempts = 0;
    bool takeover_committed = false;
    std::set<std::pair<std::string, uint64_t>> applied_interruptions;
    std::map<std::string, uint64_t> allocated, distributed_allocated;
    std::map<std::string, std::string> handoff_requests;
    std::set<std::string> handoff_done_requests;
    std::vector<Runtime::RuntimeTrigger> pending_kv_pressure_triggers;
    std::set<std::string> active_kv_pressure_domains;
    std::set<std::string> kv_pressure_blocked_requests;
    std::set<std::string> prefix_sources_ready;
    PublishedPrefixIndex prefix_index;
    std::string current_control_event;
    std::map<std::string, std::string> prefix_results;
    std::map<std::string, bool> prefix_tail_budget;
    std::map<std::string, std::pair<std::string, bool>> swap_calls;
    std::vector<std::string> swap_out_batch;
    size_t swap_out_pending = 0;
    const auto advance_runtime = [&](Runtime::RuntimeTrigger trigger) {
        // Offload keeps the victim reservation until its whole batch completes.
        // Preserve the released admission slots for the blocked priority candidate,
        // including arrivals and unrelated completions during the network transfer.
        trigger.defer_admission = trigger.defer_admission || swap_out_pending != 0;
        return machine.advance(trigger);
    };
    uint64_t swap_sequence = 0;
    std::map<std::string, Runtime::RuntimeRequestInput> prefix_ready_inputs;
    std::map<std::string, std::vector<Runtime::RuntimeRequestInput>> prefix_waiting;

    std::map<std::string, Runtime::ModelExecutionCall> calls;
    std::map<std::string, std::vector<FragmentResourceIntent>> stages;
    std::map<std::string, std::pair<std::string, size_t>> stage_location;
    std::map<std::string, size_t> stage_dependencies, remaining_stages;
    std::map<std::string, std::vector<std::string>> stage_successors;
    std::set<std::string> completed_stages;
    const bool buffered = (partition_program && !partition_program->buffers.empty()) || !p.tilelang_kernels.empty() || p.decode_dispatch.enabled();
    const bool compact_operation_evidence =
        request.request_metrics_only && !joint_checkpoint && !runtime_plan.partial_boundary &&
        !partition_program && !device_commands && (!host_work || online_return) && !buffered &&
        !trace_iteration && !trace_kv && !trace_network &&
        !trace.policy.prefill_decode_separation;
    const bool retire_completed_calls = compact_operation_evidence &&
        (incremental || trace.policy.pressure_policy == "disabled") && !trace.policy.fabric_backpressure_active &&
        trace.runtime_interruptions.empty();
    size_t retired_fragment_count = 0;
    const bool numeric_dense_sequence=std::any_of(p.tilelang_kernels.begin(),p.tilelang_kernels.end(),
        [](const auto &selection){return !selection.rank_programs.empty();});
    std::map<std::string, uint64_t> buffer_capacities;
    if (p.decode_dispatch.enabled())
        buffer_capacities.emplace("flash_decode_v262/shared_scratch", p.decode_dispatch.buffer_capacity_bytes);
    if (partition_program)
        for (const auto &[id, pool] : partition_program->buffers) {
            if(p.parallel_plan.enabled()) {
                for(const auto& replica:p.parallel_plan.replicas)for(const auto& stage:replica.stages)
                    buffer_capacities[parallel_group(replica)+"/buffer/"+stage.stage_id+"/"+id]=pool.capacity_bytes;
            } else buffer_capacities[id] = pool.capacity_bytes;
        }
    for(const auto& [id,capacity]:tilelang_buffer_capacities(p, p.explicit_rank_execution ? participants.size() : 1, participants)){
        if(!buffer_capacities.emplace(id,capacity).second)throw std::runtime_error("TILELANG_MODEL_BUFFER_COLLISION");
    }
    Execution::FragmentBufferState buffers(buffer_capacities);
    // Ordered insertion preserves deterministic ready-event order across calls.
    std::vector<BufferWait> buffer_waiters;
    std::map<std::string, uint64_t> buffer_ready_times;
    std::map<std::string, std::string> demand_stage;
    std::map<std::string, uint64_t> pending;
    std::map<std::string, NetworkDemandRecord> demands;
    std::map<std::string, std::string> demand_call;
    // Runtime pressure scopes are placement-group identities, not physical fabric
    // domain IDs. Keep the resolved scopes and complete batch membership so a shared
    // transfer throttles every affected runtime request.
    std::map<std::string, std::vector<std::string>> demand_runtime_scopes;
    std::map<std::string, std::vector<std::string>> demand_runtime_request_ids;
    std::set<std::string> committed_feedback_ids;
    std::map<uint64_t, std::vector<Runtime::RuntimeRequestInput>> arrivals;
    std::map<uint64_t, std::vector<Runtime::RuntimeRequestInput>> engine_arrivals;
    std::map<std::string, uint64_t> grouped_engine_entry;
    uint64_t frontend_free_ps = 0, enqueue_free_ps = 0;
    uint64_t handoff_ps = 0;
    std::vector<uint64_t> prepare_free(boundary_cost.prepare_workers, 0);
    struct PreparedInput {
        Runtime::RuntimeRequestInput input;
        size_t arrival_index;
    };
    std::map<uint64_t, std::vector<PreparedInput>> prepared;
    uint64_t response_free_ps = 0, writer_free_ps = 0;
    std::vector<Runtime::RuntimeRequestInput> submission;
    if (boundary_cost.submit_all && trace.requests.size() > boundary_cost.ingress_batch_limit)
        throw std::runtime_error("REQUEST_TRANSACTION_LIMIT_EXCEEDED");
    struct PendingTokenDelivery {
        uint64_t time_ps;
        std::string event_id;
    };
    std::map<std::string, PendingTokenDelivery> last_token_delivery;
    struct DeliveryOrigin {
        std::string call_id;
        uint64_t engine_ready_ps;
        uint64_t delivery_service_ps;
        uint64_t first_token_extra_ps;
        uint64_t response_wait_ps;
        uint64_t response_service_ps;
        uint64_t write_wait_ps;
        uint64_t write_service_ps;
    };
    std::map<std::string, DeliveryOrigin> delivery_calls;
    uint64_t client_active_requests = 0;
    std::map<std::string, std::unique_ptr<Fabric::IFabricModule>> modules;
    std::map<std::string, Fabric::TransferResult> async_results;
    std::map<std::string, std::string> async_ready_events;
    std::map<std::string, FabricWake> fabric_wakes;
    std::map<std::string, FabricIntervention> fabric_interventions;
    std::set<std::string> async_started;
    uint64_t event_sequence = 0;
    const auto phase_service = [&](Runtime::ModelCallPhase phase) {
        return phase == Runtime::ModelCallPhase::Prefill ? trace.policy.runtime_prefill_service_ps
                                                        : trace.policy.runtime_decode_service_ps;
    };
    const auto emit_runtime = [&](RuntimeEventKind kind, const std::string &id,
                                  const std::string &call, uint64_t time) {
        S1RuntimeEvent e;
        e.event_id = "runtime::" + std::to_string(event_sequence);
        e.kind = kind;
        e.request_id = id;
        e.batch_id = call;
        if (!call.empty()) {
            e.model_execution_call_id = call;
            e.iteration_id = calls.at(call).iteration_id;
            const auto &model_call = calls.at(call);
            e.model_phase = Runtime::to_string(model_call.phase);
            if (model_call.phase == Runtime::ModelCallPhase::Mixed && !id.empty())
                e.model_phase = model_call.is_prefill(id) ? "prefill" : "decode";
            // Use the engine's batch identity on issue, feedback and return.
            // Auxiliary calls without a batch keep their call-id fallback.
            if (!model_call.batch_id.empty())
                e.batch_id = model_call.batch_id;
        }
        if (kind == RuntimeEventKind::BatchIssue)
            e.batch_request_ids = calls.at(call).request_ids;
        const auto record_group = [&](const std::string &request_id) {
            const auto &group = sources.at(request_id).business_group_id;
            if (!group.empty())
                e.request_business_groups.emplace(request_id, group);
        };
        if (!id.empty())
            record_group(id);
        for (const auto &member : e.batch_request_ids)
            record_group(member);
        e.event_time_ps = time;
        e.logical_step = runtime_events.events.size();
        e.detail = "dense_execution.v1;device_profile=" + p.device_profile_id;
        if (online_return && kind == RuntimeEventKind::BatchIssue) {
            const auto &issued = calls.at(call);
            if (issued.recompute) e.detail += ";recompute=1";
            if (const auto *work = phase_host_work(issued.phase)) {
                const auto cost = total_return(issued, *work);
                if (host_work->phases.count("decode") &&
                    host_work->phases.at("decode").return_per_context_token_ps)
                    e.detail += ";decode_context_tokens=" + std::to_string(decode_context(issued));
                if (pair_units_left)
                    e.detail += ";pair_units_left=" + std::to_string(pair_units_left);
                if (shared_stalls.count(call))
                    e.detail += ";shared_stall_ps=" + std::to_string(shared_stalls.at(call));
                e.detail += ";online_return_ps=" + std::to_string(cost);
            }
        }
        if (kind == RuntimeEventKind::DecodeStep && !phase_host_work(calls.at(call).phase) &&
            !trace.policy.runtime_service_profile_id.empty()) {
            // All members share one return event. Audit by call identity, never
            // sum this value over individual output tokens.
            e.detail += ";phase_service_ps=" + std::to_string(phase_service(calls.at(call).phase));
        }
        if (boundary_cost.enabled())
            e.detail += ";request_boundary_profile=" + boundary_cost.profile_id;
        if (runtime_plan.token_budget && kind == RuntimeEventKind::BatchIssue) {
            const auto &model_call = calls.at(call);
            uint64_t prefill_tokens = 0, decode_tokens = 0;
            for (const auto &member : model_call.request_ids) {
                auto &tokens = model_call.is_prefill(member) ? prefill_tokens : decode_tokens;
                tokens += model_call.token_end.at(member) - model_call.token_begin.at(member);
            }
            e.detail += ";prefill_tokens=" + std::to_string(prefill_tokens) +
                        ";decode_tokens=" + std::to_string(decode_tokens) +
                        ";max_batch_tokens=" + std::to_string(trace.policy.max_batch_tokens);
        }
        if (kind == RuntimeEventKind::Admit && grouped_engine_entry.count(id))
            e.detail += ";engine_entry_ps=" + std::to_string(grouped_engine_entry.at(id));
        if (kind == RuntimeEventKind::Admit && prefix_results.count(id))
            e.detail += ";prefix_policy=tilesim.physical_longest_prefix.v1;automatic_prefix=" +
                        prefix_results.at(id) +
                        ";prefix_tokens=" + std::to_string(sources.at(id).prefix_reuse_tokens) +
                        ";prefix_source=" + sources.at(id).prefix_source_request_id;
        if (trace.runtime_replay.enabled())
            e.detail += ";runtime_mode=recorded_batch_structure_replay";
        if (!id.empty() && kind != RuntimeEventKind::Complete)
            e.kv_tokens = sources.at(id).prompt_tokens + sources.at(id).decode_tokens - 1;
        for (const auto &state : machine.snapshot()) {
            using Life = Runtime::RuntimeRequestLifecycle;
            if (state.lifecycle == Life::PrefillReady || state.lifecycle == Life::PrefillRunning ||
                state.lifecycle == Life::DecodeReady || state.lifecycle == Life::DecodeRunning ||
                state.lifecycle == Life::HandoffWaiting || state.lifecycle == Life::RestoreWaiting)
                ++e.active_requests;
        }
        ++event_sequence;
        runtime_events.events.push_back(std::move(e));
    };
    const auto append = [&](const ResourceSemanticStepResult &step) {
        checked(step.result);
        const auto first_record=report.operations.size();
        if (compact_operation_evidence) {
            for (const auto &operation : step.operations) {
                ResourceOperationRecord summary;
                summary.contract = operation.contract;
                summary.owner = operation.owner;
                summary.operation_kind = operation.operation_kind;
                summary.state = operation.state;
                summary.start_time_ps = operation.start_time_ps;
                summary.completion_time_ps = operation.completion_time_ps;
                for (const auto *key : {"placement_id", "profile_id", "stream_id",
                                       "kernel_service_attribution_ps", "committed_control_event_id",
                                       "kernel_family", "profile_selection", "profile_scope_fallback_reason"}) {
                    const auto attribute = operation.attributes.find(key);
                    if (attribute != operation.attributes.end())
                        summary.attributes.insert(*attribute);
                }
                report.operations.push_back(std::move(summary));
            }
        } else {
            report.operations.insert(report.operations.end(), step.operations.begin(), step.operations.end());
        }
        if(!compact_operation_evidence && p.parallel_plan.enabled())for(size_t i=first_record;i<report.operations.size();++i) {
            auto& record=report.operations[i];
            if(record.contract.resource_kind!="kv_cache")continue;
            const auto get=[&](const char* key) {const auto it=record.attributes.find(key);return it==record.attributes.end()?std::string{}:it->second;};
            auto pool=get("destination_pool");if(pool.empty())pool=get("source_pool");
            const auto marker=pool.find("/kv/");
            if(pool.rfind("parallel::",0)==0&&marker!=std::string::npos) {
                record.attributes["parallel_replica"]=pool.substr(10,marker-10);
                const auto begin=marker+4;
                record.attributes["pipeline_stage"]=pool.substr(begin,pool.find('/',begin)-begin);
            }
        }
        for (const auto &item : step.feedback) {
            ResourceFeedback feedback = item;
            checked(normalize_resource_feedback(feedback));
            if (!committed_feedback_ids.insert(feedback.feedback_id).second)
                throw std::runtime_error("DENSE_DUPLICATE_RESOURCE_FEEDBACK");
            if (!compact_operation_evidence)
                report.feedback.push_back(feedback);
            const auto trigger = runtime_trigger_from_resource_feedback(feedback);
            if (trigger) {
                if (!compact_operation_evidence)
                    report.runtime_triggers.push_back(*trigger);
                if (multirank_pd && feedback.kind == ResourceFeedbackKind::KvPressureChanged)
                    pending_kv_pressure_triggers.push_back(*trigger);
            }
        }
    };
    const auto annotate_device_lineage = [&](const std::string &fragment_id,
                                             const std::string &phase_id) {
        if (compact_operation_evidence)
            return;
        const auto &location = stage_location.at(fragment_id);
        if (!stages.at(location.first).at(location.second).device_task)
            return;
        const auto device = std::find_if(
            report.operations.rbegin(), report.operations.rend(), [&](const auto &operation) {
                return operation.contract.fragment_id == fragment_id &&
                       operation.contract.resource_kind == "device";
            });
        if (device == report.operations.rend())
            return;
        const auto fabric = std::find_if(
            report.fabric_timeline.rbegin(), report.fabric_timeline.rend(),
            [&](const auto &record) { return record.phase_id == phase_id; });
        if (fabric == report.fabric_timeline.rend())
            return;
        auto &annotations = fabric->resource_annotations;
        annotations["s4_task_id"] = device->contract.operation_id;
        const auto copy_attribute = [&](const char *source, const char *destination) {
            const auto value = device->attributes.find(source);
            if (value != device->attributes.end())
                annotations[destination] = value->second;
        };
        copy_attribute("profile_id", "s4_device_profile");
        copy_attribute("profile_selection", "s4_device_profile_selection");
        copy_attribute("calibration_asset_id", "s4_device_profile_asset_id");
        copy_attribute("profile_claim_scope", "s4_device_profile_claim_scope");
        copy_attribute("stream_id", "s4_stream_id");
        annotations["s4_match_status"] = "matched";
    };
    const auto apply_control = [&](const Memory::KVCacheOperation &operation,
                                   const std::string &cause) {
        auto step = coordinator.apply_kv_cache_control(operation);
        for (auto &record : step.operations)
            record.attributes["committed_control_event_id"] = cause;
        append(step);
    };
    const auto parallel_refs = [&](const S1RuntimeRequest& source,bool decode) {
        std::vector<std::pair<Memory::KVPlacementRef,uint64_t>> refs;
        const auto& replica=parallel_replica(p,source);
        for(const auto& stage:replica.stages) for(size_t rank=0;rank<stage.tp_devices.size();++rank)
            refs.push_back({parallel_kv_placement(p,replica,stage,rank,decode),parallel_stage_token_bytes(p,stage)});
        return refs;
    };
    const auto parallel_prefix_alignment = [&](const S1RuntimeRequest& source) {
        uint64_t alignment=1;
        for(const auto& [ref,stride]:parallel_refs(source,false)) {
            (void)ref;const auto unit=kv.page_size_bytes/std::gcd(kv.page_size_bytes,stride);
            if(alignment/std::gcd(alignment,unit)>1048576/unit)throw std::runtime_error("PARALLEL_PREFIX_ALIGNMENT_BUDGET");
            alignment=std::lcm(alignment,unit);
        }
        return alignment;
    };
    const auto acquire_parallel_prefix = [&](const Runtime::RuntimeRequestInput& a,const PublishedPrefixIndex::Match& match,uint64_t now) {
        if(!match.tokens)return false;
        if(match.tokens%parallel_prefix_alignment(sources.at(a.request_id)))
            throw std::runtime_error("PARALLEL_PREFIX_REQUIRES_FULL_PHYSICAL_PAGES");
        auto candidate=coordinator;
        std::vector<ResourceSemanticStepResult> accepted;
        for(const auto& [ref,stride]:parallel_refs(sources.at(a.request_id),false)) {
            Memory::KVCacheOperation op;
            op.schema_version="tilesim.kv-cache.operation.v2";
            op.operation_id="prefix_acquire::"+a.request_id+"::"+ref.pool_id;
            op.request_id=a.request_id;op.fragment_id=op.model_execution_call_id=op.operation_id;
            op.kind=Memory::KVOperationKind::Allocate;op.content_key=match.source_id;
            op.bytes=match.tokens*stride;op.destination_pool=ref.pool_id;op.destination=ref;
            op.allow_prefix_reuse=op.require_prefix_reuse=true;op.data_ready=true;op.event_time_ps=now;
            auto step=candidate.apply_kv_cache_control(op);
            if(!step.result.succeeded()) {
                const auto& code=step.result.errors.front().code;
                if(code=="KV_PREFIX_NOT_READY"||code=="KV_CAPACITY_EXCEEDED")return false;
                checked(step.result);
            }
            accepted.push_back(std::move(step));
        }
        coordinator=std::move(candidate);
        const auto key=std::to_string(a.request_id.size())+":"+a.request_id;
        for(const auto& [ref,stride]:parallel_refs(sources.at(a.request_id),false))
            distributed_allocated[key+"::pool::"+ref.pool_id]=match.tokens*stride;
        for(auto& step:accepted) {
            for(auto& record:step.operations)record.attributes["committed_control_event_id"]=current_control_event;
            append(step);
        }
        allocated[a.request_id]=match.tokens*bytes_per_token;
        return true;
    };
    const auto find_prefix = [&](const Runtime::RuntimeRequestInput &a, uint64_t now) {
        const auto &source = sources.at(a.request_id);
        if (!source.automatic_prefix_cache)
            return PublishedPrefixIndex::Match{source.prefix_source_request_id,
                                               a.prefix_reuse_tokens};
        auto match = prefix_index.longest(
            source.prompt_token_ids, source.prompt_tokens - 1, [&](const std::string &id) {
                if(p.parallel_plan.enabled()) {
                    if(sources.at(id).placement_group_id!=source.placement_group_id)return uint64_t{0};
                    uint64_t count=UINT64_MAX;
                    for(const auto& [ref,stride]:parallel_refs(source,false))
                        count=std::min(count,coordinator.kv_cache_.ready_prefix_bytes(id,ref.pool_id,now)/stride);
                    return count;
                }
                return coordinator.kv_cache_.ready_prefix_bytes(id, "tp_group", now) / bytes_per_token;
            });
        if(p.parallel_plan.enabled()) {
            const auto unit=parallel_prefix_alignment(source);
            match.tokens=match.tokens/unit*unit;
        } else if (!prefix_tail_budget.at(a.request_id)) {
            const auto aligned_tokens =
                kv.page_size_bytes / std::gcd(kv.page_size_bytes, bytes_per_token);
            match.tokens = (match.tokens / aligned_tokens) * aligned_tokens;
        }
        return match;
    };
    probe_prefix = [&](const Runtime::RuntimeRequestInput &a, uint64_t now) {
        return find_prefix(a, now).tokens;
    };
    acquire_prefix = [&](const Runtime::RuntimeRequestInput &a, uint64_t now) -> uint64_t {
        auto &source = sources.at(a.request_id);
        if (!source.automatic_prefix_cache)
            return a.prefix_reuse_tokens;
        const auto match = find_prefix(a, now);
        source.prefix_reuse_tokens = 0;
        source.prefix_source_request_id.clear();
        prefix_results[a.request_id] = "miss_recompute";
        if (!match.tokens)
            return 0;
        if(p.parallel_plan.enabled()) {
            if(!acquire_parallel_prefix(a,match,now))return 0;
            source.prefix_reuse_tokens=match.tokens;source.prefix_source_request_id=match.source_id;
            prefix_results[a.request_id]="hit";
            return match.tokens;
        }
        Memory::KVCacheOperation op;
        op.operation_id = "prefix_acquire::" + a.request_id;
        op.request_id = a.request_id;
        op.fragment_id = op.model_execution_call_id = op.operation_id;
        op.kind = Memory::KVOperationKind::Allocate;
        op.content_key = match.source_id;
        op.bytes = match.tokens * bytes_per_token;
        op.destination_pool = "tp_group";
        op.allow_prefix_reuse = op.require_prefix_reuse = true;
        op.data_ready = op.bytes % kv.page_size_bytes == 0;
        op.event_time_ps = now;
        auto step = coordinator.apply_kv_cache_control(op);
        if (!step.result.succeeded()) {
            const auto &code = step.result.errors.front().code;
            if (code == "KV_PREFIX_NOT_READY" || code == "KV_CAPACITY_EXCEEDED")
                return 0;
            checked(step.result);
        }
        for (auto &record : step.operations)
            record.attributes["committed_control_event_id"] = current_control_event;
        append(step);
        allocated[a.request_id] = op.bytes;
        source.prefix_reuse_tokens = match.tokens;
        source.prefix_source_request_id = match.source_id;
        prefix_results[a.request_id] = "hit";
        return match.tokens;
    };
    const auto next = [&](DesTransition &t, const std::string &kind, const std::string &subject,
                          uint64_t time, Boundary boundary, Origin origin,
                          const std::string &cause) {
        if (input.range.to_subsystem == SubsystemId::S2 &&
            (kind == "stage_ready" || kind == "stage_submit"))
            boundary = Boundary::ResourceOperation;
        const auto ordinal=std::to_string(event_sequence++);
        // Keep the kernel's documented lexicographic ID tie-break, but make the
        // new distinct-rank path's decimal creation sequence lexically sortable.
        const auto id="dense::"+(numeric_dense_sequence?std::string(20-ordinal.size(),'0'):std::string{})+ordinal;
        t.emitted_events.push_back(event(id, subject, kind, time, boundary, origin, cause));
    };
    const auto schedule_ready_stage = [&](DesTransition &t, const std::string &stage,
                                          uint64_t data_ready_ps, const std::string &cause) {
        const auto submitted = host_submissions.find(stage);
        const auto ready_ps = submitted == host_submissions.end()
                                  ? data_ready_ps
                                  : std::max(data_ready_ps, submitted->second.ready_ps);
        next(t, buffered ? "stage_ready" : "stage_submit", stage, ready_ps,
             Boundary::ExecutionFragment, Origin::ExecutionSemantics, cause);
    };
    const auto *proxy = partition_program && partition_program->network_proxy_progress
        ? &*partition_program->network_proxy_progress : nullptr;
    using ProxyChannelKey = std::tuple<uint64_t, std::string, std::string>;
    struct ProxyChannelState {
        uint64_t credits_in_use = 0;
        std::deque<std::pair<std::string, std::string>> waiting;
    };
    std::map<ProxyChannelKey, ProxyChannelState> proxy_channels;
    std::map<std::string, ProxyChannelKey> in_flight_proxy;
    const auto uses_proxy = [&](const NetworkDemandRecord &demand) {
        if (!proxy)
            return false;
        const auto *domain = runtime_plan.select_network_domain(demand.contract.source_endpoint,
                                                   demand.contract.destination_endpoint);
        return domain && domain->domain_id == proxy->domain_id;
    };
    const auto proxy_time = [&](const NetworkDemandRecord &demand, uint64_t now, uint64_t service) {
        return std::max(proxy->advance(demand.contract.source_endpoint, now, service),
                        proxy->advance(demand.contract.destination_endpoint, now, service));
    };
    const auto post_proxy_transfer = [&](DesTransition &t, const ProxyChannelKey &key,
            const std::string &demand_id, uint64_t now, const std::string &ready,
            const std::string &credit_release) {
        auto &state = proxy_channels.at(key);
        if (state.credits_in_use >= proxy->channel_credits ||
            !in_flight_proxy.emplace(demand_id, key).second)
            throw std::runtime_error("DENSE_NETWORK_PROXY_DUPLICATE_OR_EXHAUSTED");
        ++state.credits_in_use;
        next(t, "network_proxy_posted", demand_id,
             proxy_time(demands.at(demand_id), now, proxy->post_service_ps),
             Boundary::CommunicationDemand, Origin::NetworkHardwareResources, ready);
        if (!credit_release.empty())
            t.emitted_events.back().event.dependency_event_ids.push_back(credit_release);
    };
    const auto emit_fabric_update = [&](Fabric::FabricAsyncUpdate update,
                                        const std::string &domain, uint64_t now,
                                        const std::string &cause, DesTransition &t) {
        for (auto &[id,result] : update.completed) {
            if (!async_results.emplace(id,std::move(result)).second)
                throw std::runtime_error("DENSE_NETWORK_COMPLETED_TWICE");
            next(t,"network_result_ready",id,async_results.at(id).finish_time_ps,
                 Boundary::CommunicationDemand,Origin::NetworkHardwareResources,cause);
            t.emitted_events.back().event.dependency_event_ids.push_back(async_ready_events.at(id));
        }
        for (const auto &[id,active] : update.pressure_changes)
            next(t,active ? "network_pressure_active" : "network_pressure_relief",id,now,
                 Boundary::CommunicationDemand,Origin::NetworkHardwareResources,cause);
        if (update.progress.wake_ps) {
            next(t,"fabric_service",domain,*update.progress.wake_ps,
                 Boundary::CommunicationDemand,Origin::NetworkHardwareResources,cause);
            fabric_wakes.emplace(t.emitted_events.back().event.event_id,
                                 FabricWake{domain,update.progress.epoch});
        }
    };
    const auto grant_buffer = [&](const BufferWait &waiting, uint64_t now,
                                  const std::string &release, DesTransition &t) {
        next(t, "buffer_grant", waiting.stage, now, Boundary::ExecutionFragment,
             Origin::ExecutionSemantics, waiting.ready_event);
        if (!release.empty())
            t.emitted_events.back().event.dependency_event_ids.push_back(release);
    };
    const auto schedule_demands = [&](const ResourceSemanticStepResult &step,
                                      const std::string &call, const std::string &stage,
                                      uint64_t now, const std::string &cause, DesTransition &t) {
        for (auto demand : step.network_demands) {
            const auto &location = stage_location.at(stage);
            const auto &fragment = stages.at(location.first).at(location.second).fragment;
            if (partition_program || fragment.operation_kind == "moe_dispatch" ||
                fragment.operation_kind.find("moe_dispatch/") == 0 ||
                fragment.operation_kind == "moe_tp_reduce" ||
                fragment.operation_kind == "moe_return")
                demand.data_request_id = fragment.data_request_id;
            const auto id = demand.contract.demand_id;
            if (!demands.emplace(id, demand).second)
                throw std::runtime_error("DENSE_DUPLICATE_DEMAND");
            demand_call[id] = call;
            demand_stage[id] = stage;
            ++pending[stage];
            if (!compact_operation_evidence)
                report.network_demands.push_back(demand);
            next(t, "network_ready", id, std::max(now, demand.earliest_ready_time_ps),
                 Boundary::CommunicationDemand,
                 demand.source_module == "kv_cache" ? Origin::KvCacheModel
                                                    : Origin::CollectiveSemantics,
                 cause);
        }
    };
    const auto begin_swap = [&](const std::string &id, bool out, uint64_t now,
                                const std::string &cause, DesTransition &t) {
        Runtime::ModelExecutionCall call;
        call.call_id = "swap::" + id + "::" + std::to_string(swap_sequence++);
        call.request_ids = {id};
        call.phase = Runtime::ModelCallPhase::Router;
        calls.emplace(call.call_id, call);
        swap_calls.emplace(call.call_id, std::make_pair(id, out));
        FragmentResourceIntent transfer;
        auto &f = transfer.fragment;
        f.fragment_id = call.call_id + "::kv";
        f.request_id = f.data_request_id = id;
        f.model_execution_call_id = call.call_id;
        f.batch_id = call.batch_id;
        f.iteration_id = call.iteration_id;
        f.partition_reference = p.model_revision + "::physical_kv_swap_v1";
        f.local_partition_id = f.operation_kind = out ? "kv_swap_out" : "kv_swap_in";
        f.modeling_granularity = "cache_page";
        f.completion_condition = "all_resources_completed";
        transfer.expected_fragment_count_for_call = 1;
        Memory::KVCacheOperation op;
        op.operation_id = f.fragment_id;
        op.request_id = id;
        op.fragment_id = f.fragment_id;
        op.model_execution_call_id = call.call_id;
        op.kind = Memory::KVOperationKind::Migrate;
        op.bytes = allocated.at(id);
        op.source_pool = out ? participants.front() : trace.policy.swap_endpoint;
        op.destination_pool = out ? trace.policy.swap_endpoint : participants.front();
        op.transfer_purpose = f.operation_kind;
        transfer.kv_operation = op;
        stages[call.call_id] = {transfer};
        stage_location[f.fragment_id] = {call.call_id, 0};
        stage_dependencies[f.fragment_id] = 0;
        remaining_stages[call.call_id] = 1;
        next(t, "stage_submit", f.fragment_id, now, Boundary::ExecutionFragment,
             Origin::KvCacheModel, cause);
    };
    const auto issue = [&](const Runtime::RuntimeDecision &decision, uint64_t now,
                           const std::string &cause, DesTransition &t) {
        checked(decision.result);
        for (const auto &id : decision.incremental_admissions)
            emit_runtime(RuntimeEventKind::Admit, id, "", now);
        for (const auto &intent : decision.cache_intents) {
            if (incremental && intent.intent_kind == "discard_for_recompute") {
                Memory::KVCacheOperation release;
                release.operation_id = release.fragment_id = intent.intent_id;
                release.request_id = intent.request_id;
                release.model_execution_call_id = intent.intent_id;
                release.kind = Memory::KVOperationKind::Release;
                release.event_time_ps = now;
                apply_control(release, cause);
                allocated.erase(intent.request_id);
                emit_runtime(RuntimeEventKind::MemoryBackpressure, intent.request_id, "", now);
                runtime_events.events.back().detail += ";action=discard_for_recompute";
                continue;
            }
            if (intent.intent_kind == "allocate") {
                const auto &source = sources.at(intent.request_id);
                if (source.prefix_reuse_tokens && !source.automatic_prefix_cache && p.parallel_plan.enabled()) {
                    Runtime::RuntimeRequestInput a;a.request_id=intent.request_id;
                    if(!acquire_parallel_prefix(a,{source.prefix_source_request_id,source.prefix_reuse_tokens},now))
                        throw std::runtime_error("PARALLEL_PREFIX_NOT_PHYSICALLY_READY");
                }
                if (source.prefix_reuse_tokens && !source.automatic_prefix_cache && !p.parallel_plan.enabled()) {
                    Memory::KVCacheOperation op;
                    op.operation_id = "prefix_acquire::" + intent.request_id;
                    op.request_id = intent.request_id;
                    op.fragment_id = op.operation_id;
                    op.model_execution_call_id = op.operation_id;
                    op.kind = Memory::KVOperationKind::Allocate;
                    op.content_key = source.prefix_source_request_id;
                    op.bytes = source.prefix_reuse_tokens * bytes_per_token;
                    op.destination_pool = "tp_group";
                    op.allow_prefix_reuse = op.require_prefix_reuse = true;
                    op.data_ready = op.bytes % kv.page_size_bytes == 0;
                    op.event_time_ps = now;
                    apply_control(op, cause);
                    allocated[intent.request_id] = op.bytes;
                }
                if (!incremental)
                    emit_runtime(RuntimeEventKind::Admit, intent.request_id, "", now);
            }
            if (intent.intent_kind == "swap_in")
                begin_swap(intent.request_id, false, now, cause, t);
            if (intent.intent_kind == "handoff") {
                const auto &id = intent.request_id;
                Runtime::ModelExecutionCall handoff;
                handoff.call_id = "physical::" + intent.intent_id;
                handoff.request_ids = {id};
                handoff.phase =
                    Runtime::ModelCallPhase::Router; // Resource-only call; no model work.
                if (!calls.emplace(handoff.call_id, handoff).second)
                    throw std::runtime_error("DENSE_DUPLICATE_CALL");
                handoff_requests.emplace(handoff.call_id, id);
                std::vector<FragmentResourceIntent> transfers;
                if(parallel_pd) {
                    const auto from=parallel_refs(sources.at(id),false),to=parallel_refs(sources.at(id),true);
                    const auto key=std::to_string(id.size())+":"+id;
                    for(size_t n=0;n<from.size();++n) {
                        const auto& src=from[n].first;const auto& dst=to[n].first;
                        const auto bytes=distributed_allocated.at(key+"::pool::"+src.pool_id);
                        FragmentResourceIntent allocation;
                        auto& f=allocation.fragment;f.fragment_id=handoff.call_id+"::destination::"+std::to_string(n);
                        f.request_id=f.data_request_id=id;f.model_execution_call_id=handoff.call_id;
                        f.partition_reference=p.model_revision+"::parallel_pd_copy_v1";
                        f.local_partition_id="pd_destination";f.operation_kind="pd_destination";
                        f.modeling_granularity="cache_page";f.completion_condition="all_resources_completed";
                        auto& op=allocation.kv_operation.emplace();op.schema_version="tilesim.kv-cache.operation.v2";
                        op.operation_id=f.fragment_id+"::kv";op.request_id=id;op.fragment_id=f.fragment_id;op.model_execution_call_id=handoff.call_id;
                        op.kind=Memory::KVOperationKind::Allocate;op.bytes=bytes;op.content_key=id;
                        op.destination_pool=dst.pool_id;op.destination=dst;op.data_ready=false;
                        transfers.push_back(allocation);
                        auto copy=allocation;auto& cf=copy.fragment;
                        cf.fragment_id=handoff.call_id+"::copy::"+std::to_string(n);cf.local_partition_id="pd_copy";cf.operation_kind="pd_copy";
                        cf.dependency_fragment_ids={f.fragment_id};
                        auto& read=*copy.kv_operation;read.operation_id=cf.fragment_id+"::kv";read.fragment_id=cf.fragment_id;
                        read.kind=Memory::KVOperationKind::RemoteRead;read.source_pool=src.pool_id;read.source=src;
                        read.page_ids=coordinator.kv_cache_.request_page_ids(id,src);
                        read.transfer_purpose="pd_handoff_copy";
                        transfers.push_back(std::move(copy));
                        distributed_allocated[key+"::pool::"+dst.pool_id]=bytes;
                    }
                }
                const size_t count = multirank_pd ? tp : 1;
                for (size_t rank = 0; !parallel_pd && rank < count; ++rank) {
                    const auto &source = multirank_pd ? participants[rank] : p.pd_prefill_device;
                    const auto &destination = multirank_pd ? p.pd_decode_devices[rank] : p.pd_decode_device;
                    FragmentResourceIntent transfer;
                    auto &f = transfer.fragment;
                    f.fragment_id = handoff.call_id + "::kv" +
                                    (multirank_pd ? "/rank" + std::to_string(rank) : "");
                    f.request_id = id;
                    f.model_execution_call_id = handoff.call_id;
                    f.batch_id = handoff.batch_id;
                    f.iteration_id = handoff.iteration_id;
                    f.partition_reference = p.model_revision + "::physical_kv_handoff_v1";
                    f.local_partition_id = "kv_handoff";
                    f.operation_kind = "kv_handoff";
                    f.modeling_granularity = "cache_page";
                    f.completion_condition = "all_resources_completed";
                    transfer.expected_fragment_count_for_call = count;
                    Memory::KVCacheOperation op;
                    op.operation_id = multirank_pd ? intent.intent_id + "/rank" + std::to_string(rank)
                                                   : intent.intent_id;
                    op.request_id = id;
                    op.fragment_id = f.fragment_id;
                    op.model_execution_call_id = handoff.call_id;
                    op.kind = Memory::KVOperationKind::Migrate;
                    op.bytes = multirank_pd ? allocated.at(id) / tp : allocated.at(id);
                    op.source_pool = source;
                    op.destination_pool = destination;
                    if (multirank_pd) {
                        op.schema_version = "tilesim.kv-cache.operation.v2";
                        op.source = kv_placement(source);
                        op.destination = kv_placement(destination);
                        op.pd_handoff_id = sources.at(id).kv_handoff_id;
                        op.disaggregation_group_id = sources.at(id).disaggregation_group_id;
                        uint64_t selected = 0;
                        for (const auto &[page_id, page] : coordinator.kv_cache_.pages())
                            if (page.content_key == id && page.owner_rank == source &&
                                selected < op.bytes) {
                                op.page_ids.push_back(page_id);
                                selected += page.valid_bytes;
                            }
                        if (selected != op.bytes)
                            throw std::runtime_error("DENSE_PD_KV_PAGE_BYTES_MISMATCH");
                    }
                    transfer.kv_operation = op;
                    transfers.push_back(std::move(transfer));
                }
                auto &owned = stages[handoff.call_id] = std::move(transfers);
                remaining_stages[handoff.call_id] = owned.size();
                for(auto& transfer:owned)transfer.expected_fragment_count_for_call=owned.size();
                for (size_t rank = 0; rank < owned.size(); ++rank) {
                    const auto &fragment = owned[rank].fragment;
                    stage_location[fragment.fragment_id] = {handoff.call_id, rank};
                    stage_dependencies[fragment.fragment_id] = fragment.dependency_fragment_ids.size();
                    for(const auto& dep:fragment.dependency_fragment_ids)stage_successors[dep].push_back(fragment.fragment_id);
                    if(!fragment.dependency_fragment_ids.empty())continue;
                    // Resource-only handoff participates in the same readiness gate
                    // as model fragments when source kernels enable buffer tracking.
                    next(t, buffered ? "stage_ready" : "stage_submit", fragment.fragment_id, now,
                         Boundary::ExecutionFragment, Origin::ExecutionSemantics, cause);
                }
            }
            if (intent.intent_kind == "release") {
                if(p.parallel_plan.enabled()) {
                    for(const auto& [ref,stride]:parallel_refs(sources.at(intent.request_id),parallel_pd&&handoff_done_requests.count(intent.request_id))) {
                        (void)stride;Memory::KVCacheOperation op;op.schema_version="tilesim.kv-cache.operation.v2";
                        op.operation_id="release::"+intent.request_id+"::"+ref.pool_id;op.request_id=intent.request_id;
                        op.fragment_id=op.model_execution_call_id=op.operation_id;op.kind=Memory::KVOperationKind::Release;
                        op.source_pool=ref.pool_id;op.source=ref;op.event_time_ps=now;apply_control(op,cause);
                    }
                }
                const auto &owners = multirank_pd && handoff_done_requests.count(intent.request_id)
                    ? p.pd_decode_devices : participants;
                const size_t count = multirank_pd ? owners.size() : 1;
                for (size_t rank = 0; !p.parallel_plan.enabled() && rank < count && allocated[intent.request_id]; ++rank) {
                    Memory::KVCacheOperation op;
                    op.operation_id = "release::" + intent.request_id +
                                      (multirank_pd ? "/rank" + std::to_string(rank) : "");
                    op.request_id = intent.request_id;
                    op.fragment_id = op.operation_id;
                    op.model_execution_call_id = "release";
                    op.kind = Memory::KVOperationKind::Release;
                    op.event_time_ps = now;
                    if (multirank_pd) {
                        op.schema_version = "tilesim.kv-cache.operation.v2";
                        op.source_pool = owners[rank];
                        op.source = kv_placement(owners[rank]);
                    }
                    apply_control(op, cause);
                }
                allocated.erase(intent.request_id);
                if (boundary_cost.enabled()) {
                    const auto delivery = last_token_delivery.find(intent.request_id);
                    if (delivery == last_token_delivery.end() || !client_active_requests)
                        throw std::runtime_error("REQUEST_BOUNDARY_COMPLETION_WITHOUT_OUTPUT");
                    next(t, "client_complete", intent.request_id, std::max(now, delivery->second.time_ps),
                         Boundary::Request, Origin::InferenceRuntime, cause);
                    t.emitted_events.back().event.dependency_event_ids.push_back(delivery->second.event_id);
                    --client_active_requests;
                } else {
                    emit_runtime(RuntimeEventKind::Complete, intent.request_id, "", now);
                }
            }
        }
        for (const auto &call : decision.model_execution_calls) {
            if (!calls.emplace(call.call_id, call).second)
                throw std::runtime_error("DENSE_DUPLICATE_CALL");
            // Kernel partition structure follows the actual device, before cost evaluation.
            const KernelEfficiencyConfig *execution_kernel = nullptr;
            if (!partition_program && !p.device_placements.empty()) {
                const auto &endpoint =
                    pd ? (call.phase == Runtime::ModelCallPhase::Prefill ? p.pd_prefill_device
                                                                         : p.pd_decode_device)
                       : participants.front();
                const auto selected = p.device_placements.find(endpoint);
                if (selected != p.device_placements.end())
                    execution_kernel = &selected->second.kernel_efficiency;
            }
            const uint64_t execution_rank_count =
                multirank_pd && call.phase != Runtime::ModelCallPhase::Prefill
                    ? p.pd_decode_devices.size()
                    : tp;
            if (execution_rank_count == 0 ||
                execution_rank_count > std::numeric_limits<uint64_t>::max() /
                                           kv_page_bytes_per_rank)
                throw std::runtime_error("DENSE_KV_PAGE_SIZE_OVERFLOW");
            stages[call.call_id] =
                build_dense_execution(p, call, sources, allocated,
                                      kv_page_bytes_per_rank * execution_rank_count,
                                      partition_program.has_value(), execution_kernel,
                                      trace_kv ? &*trace_kv : nullptr);
            if (partition_program)
                stages[call.call_id] = build_partition_execution(*partition_program, call,
                                                                 std::move(stages[call.call_id]),
                                                                 consumed_partition_windows,
                                                                 trace_network ? &*trace_network : nullptr);
            if (p.parallel_plan.enabled())
                stages[call.call_id] = expand_parallel_execution(p,call,sources,distributed_allocated,stages.at(call.call_id), trace_kv ? &*trace_kv : nullptr);
            auto &plan = stages.at(call.call_id);
            if (device_commands)
                plan = expand_device_command_program(*device_commands,
                    call.phase == Runtime::ModelCallPhase::Prefill, p.element_bytes, plan,
                    command_identities, consumed_command_rules);

            if (swap_pressure)
                for (auto &intent : plan)
                    if (intent.kv_operation && !multirank_pd)
                        intent.kv_operation->destination_pool = participants.front();
            if (pd && !multirank_pd && !parallel_pd)
                for (auto &intent : plan)
                    if (intent.device_task)
                        intent.device_task->placement_id =
                            call.phase == Runtime::ModelCallPhase::Prefill ? p.pd_prefill_device
                                                                           : p.pd_decode_device;
            if (!p.parallel_plan.enabled() && ((p.moe_des.enabled && !pd) || (!p.explicit_rank_execution && !p.device_placements.empty() &&
                                      !partition_program && !pd)))
                for (auto &intent : plan)
                    if (intent.device_task)
                        intent.device_task->placement_id = participants.front();
            // Parallel and P/D expansion may move a template task to another
            // device. Derive generated attention geometry only after placement
            // is final; imported partitions retain their declared kernel facts.
            for (auto &intent : plan) {
                if (!intent.device_task)
                    continue;
                auto &task = *intent.device_task;
                if (!partition_program && (task.kernel_family == "attention_prefill" ||
                                           task.kernel_family == "attention_decode")) {
                    const auto placement = p.device_placements.find(task.placement_id);
                    const auto &efficiency = placement == p.device_placements.end()
                                                 ? p.kernel_efficiency
                                                 : placement->second.kernel_efficiency;
                    const uint64_t tile = efficiency.enabled ? efficiency.attention_tile_q : 64;
                    const auto rank_count = task.tensor_parallel_degree ? task.tensor_parallel_degree
                                                                       : execution_rank_count;
                    if (!rank_count || p.attention_heads % rank_count)
                        throw std::runtime_error("DENSE_ATTENTION_RANK_GEOMETRY_INVALID");
                    task.attention_blocks = 0;
                    for (const auto &id : call.request_ids) {
                        const auto begin = call.token_begin.at(id), end = call.token_end.at(id);
                        if (end <= begin)
                            throw std::runtime_error("DENSE_RANK_EMPTY_WINDOW");
                        task.attention_blocks +=
                            (1 + (end - begin - 1) / tile) * (p.attention_heads / rank_count);
                    }
                }
                runtime_plan.select_scoped_device_profile(task, call);
            }
            if (const auto *work = phase_host_work(call.phase); work && !online_return) {
                // The host can submit ahead of device completion. DES still
                // waits for both the submission and data dependencies.
                auto frontier = host_work_sum(std::max(now, host_available_ps),
                    host_work_sum(work->prepare_base_ps, work->prepare_per_member_ps,
                                  call.request_ids.size()), 1);
                std::set<std::string> dispatched;
                for (const auto &intent : plan) {
                    if (!intent.device_task)
                        continue;
                    const auto &id = intent.fragment.fragment_id;
                    const auto command = command_identities.find(id);
                    const auto &owner = command == command_identities.end()
                                            ? id : command->second.logical_operation_id;
                    const auto logical = dispatched.insert(owner).second
                                             ? work->logical_dispatch_ps : 0;
                    const auto ready = host_work_sum(frontier,
                        host_work_sum(logical, work->command_submit_ps, 1), 1);
                    if (!host_submissions.emplace(id, HostSubmission{frontier, ready, logical,
                            work->command_submit_ps, owner}).second)
                        throw std::runtime_error("LOGICAL_HOST_DUPLICATE_DEVICE_COMMAND");
                    frontier = ready;
                }
                host_available_ps = frontier;
            }
            remaining_stages[call.call_id] = plan.size();
            for (size_t i = 0; i < plan.size(); ++i) {
                const auto &f = plan[i].fragment;
                if (!stage_location.emplace(f.fragment_id, std::make_pair(call.call_id, i)).second)
                    throw std::runtime_error("DENSE_STAGE_DUPLICATE");
                std::set<std::string> dependencies(f.dependency_fragment_ids.begin(),
                                                   f.dependency_fragment_ids.end());
                dependencies.insert(plan[i].scheduling_dependency_fragment_ids.begin(),
                                    plan[i].scheduling_dependency_fragment_ids.end());
                // Preserve the legacy serial call order outside explicit attention DAGs.
                // This also orders logical allocations belonging to different batch members.
                if (i > 0 && f.modeling_granularity != "tile" && !p.explicit_rank_execution)
                    dependencies.insert(plan[i - 1].fragment.fragment_id);
                for (const auto &id : dependencies) {
                    const auto parent = stage_location.find(id);
                    if (parent == stage_location.end() || parent->second.first != call.call_id ||
                        parent->second.second >= i)
                        throw std::runtime_error("DENSE_STAGE_DEPENDENCY_INVALID");
                    stage_successors[id].push_back(f.fragment_id);
                }
                stage_dependencies[f.fragment_id] = dependencies.size();
            }
            account_decode(call);
            emit_runtime(RuntimeEventKind::BatchIssue, "", call.call_id, now);
            if (runtime_plan.fair_prefill) {
                uint64_t pages = 0;
                for (const auto &intent : plan) {
                    const auto &op = intent.kv_operation;
                    if (op && (op->kind == Memory::KVOperationKind::Allocate ||
                               op->kind == Memory::KVOperationKind::Grow))
                        pages += op->bytes / runtime_plan.aggregate_kv_page_bytes;
                }
                runtime_events.events.back().detail += ";kv_growth_group_pages=" +
                    std::to_string(pages) + ";kv_group_page_bytes=" +
                    std::to_string(runtime_plan.aggregate_kv_page_bytes) + ";trigger=" + decision.trigger;
                if (runtime_plan.measured_profile)
                    runtime_events.events.back().detail += ";device_cost_engine=" + runtime_plan.profile_environment.engine_version;
            }
            const auto phase_key = Runtime::to_string(call.phase);
            const bool bounded = envelope && envelope->phases.count(phase_key);
            if (envelope && call.phase == Runtime::ModelCallPhase::Mixed)
                throw std::runtime_error("RUNNER_ENVELOPE_MIXED_PHASE_UNSUPPORTED");
            if (runtime_plan.dispatch_cost || bounded) {
                if (call.phase == Runtime::ModelCallPhase::Mixed)
                    throw std::runtime_error("DENSE_RUNTIME_DISPATCH_MIXED_UNSUPPORTED");
                const auto service = bounded ? envelope->phases.at(phase_key).dispatch_ps :
                                     call.phase == Runtime::ModelCallPhase::Prefill
                                         ? trace.policy.runtime_prefill_dispatch_ps
                                         : trace.policy.runtime_decode_dispatch_ps;
                const auto dispatch_start_ps = std::max(now, dispatch_available_ps);
                if (bounded && !pending_runner.emplace(call.call_id, PendingRunner{
                        runtime_events.events.size() - 1, dispatch_start_ps}).second)
                    throw std::runtime_error("RUNNER_ENVELOPE_DUPLICATE_CALL");
                dispatch_available_ps = host_work_sum(dispatch_start_ps, service, 1);
                runtime_events.events.back().detail += ";dispatch_queue_ps=" +
                    std::to_string(dispatch_start_ps - now) + ";dispatch_service_ps=" +
                    std::to_string(service);
                next(t, "runtime_dispatch_complete", call.call_id, dispatch_available_ps,
                     Boundary::ExecutionFragment, Origin::InferenceRuntime, cause);
                continue;
            }
            for (const auto &intent : plan)
                if (stage_dependencies.at(intent.fragment.fragment_id) == 0)
                    schedule_ready_stage(t, intent.fragment.fragment_id, now, cause);
        }
        if (p.parallel_plan.enabled() && !decision.model_execution_calls.empty())
            next(t,"parallel_dispatch","parallel_dispatch",now,Boundary::Request,Origin::InferenceRuntime,cause);
    };
    const auto emit_network_feedback_runtime = [&](const ResourceFeedback& feedback,
                                                    const std::string& call,
                                                    const std::string& cause, DesTransition& t) {
        const auto runtime_trigger = runtime_trigger_from_resource_feedback(feedback);
        if (!runtime_trigger)
            throw std::runtime_error("DENSE_NETWORK_FEEDBACK_TRIGGER_MISSING");

        emit_runtime(RuntimeEventKind::FabricBackpressure, feedback.request_id, call,
                     feedback.event_time_ps);
        auto& feedback_event = runtime_events.events.back();
        feedback_event.batch_id =
            feedback.batch_id.empty() ? calls.at(call).batch_id : feedback.batch_id;
        feedback_event.resource_operation_id = feedback.resource_operation_id;
        feedback_event.network_demand_id = feedback.network_demand_id;
        feedback_event.feedback_id = feedback.feedback_id;

        const auto &trigger_template = *runtime_trigger;
        const auto targets = demand_runtime_request_ids.at(feedback.subject_id);
        auto scopes = demand_runtime_scopes.at(feedback.subject_id);
        // An empty placement group denotes the shared/default fabric. Preserve
        // that scope explicitly: request-only pressure would leave other ready
        // prefill requests on the same default fabric dispatchable.
        if (scopes.empty()) {
            scopes.push_back("");
        }
        for (const auto &scope : scopes) {
            auto scoped_trigger = trigger_template;
            scoped_trigger.target_request_ids = targets;
            // RuntimeStateMachine stores a trigger with an empty domain and no
            // targets as a global/default-fabric pressure source. Keep request
            // targets for concrete placement scopes so relief remains precise.
            if (scope.empty())
                scoped_trigger.target_request_ids.clear();
            scoped_trigger.feedback_domain = scope;
            if (!compact_operation_evidence)
                report.runtime_triggers.push_back(scoped_trigger);
            issue(advance_runtime(scoped_trigger), feedback.event_time_ps, cause, t);
        }
    };
    const uint64_t admission_limit =
        config.kv_admission_watermark >= 1.0
            ? config.kv_capacity_tokens
            : static_cast<uint64_t>(
                  std::floor(static_cast<long double>(config.kv_capacity_tokens) *
                             static_cast<long double>(config.kv_admission_watermark)));
    std::map<std::string, uint64_t> reservations;
    for (const auto &[id, r] : sources) {
        Runtime::RuntimeRequestInput a;
        a.request_id = id;
        a.model_id = r.model_id;
        a.placement_group_id = r.placement_group_id;
        a.arrival_time_ps = r.arrival_time_ps;
        a.prompt_tokens = r.prompt_tokens;
        a.decode_tokens = r.decode_tokens;
        a.prefix_reuse_tokens = r.prefix_reuse_tokens;
        if (p.moe_des.enabled) {
            a.moe_routing_mode = r.moe_routing_mode == "offline_observed"
                                     ? Runtime::MoeRoutingMode::OfflineObserved
                                     : Runtime::MoeRoutingMode::OnlineDeferred;
            a.observed_expert_assignments = r.observed_expert_assignments;
        }
        a.priority_class = r.priority_class;
        const uint64_t max_context = r.prompt_tokens + r.decode_tokens - 1;
        uint64_t reserve_tokens = max_context;
        if (p.attention_window_tokens) {
            const auto chunk = std::min(r.prompt_tokens, config.chunked_prefill_tokens);
            if (p.attention_window_tokens > UINT64_MAX - chunk)
                throw std::runtime_error("DENSE_WINDOW_RANGE_OVERFLOW");
            const auto span = std::min(max_context, p.attention_window_tokens + chunk - 1);
            // An absolute interval can straddle both boundary pages; align its
            // worst offset as well as its length. This reserves physical charge.
            const auto extra = (kv_page_bytes_per_rank + bytes_per_token - 2) / bytes_per_token;
            reserve_tokens = std::min(max_context, span + extra);
        }
        const uint64_t max_bytes = reserve_tokens * bytes_per_token;
        const uint64_t planning_rank_count = multirank_pd ? p.pd_decode_devices.size() : tp;
        if (planning_rank_count == 0 ||
            planning_rank_count > std::numeric_limits<uint64_t>::max() / kv_page_bytes_per_rank)
            throw std::runtime_error("DENSE_KV_PAGE_SIZE_OVERFLOW");
        const uint64_t planning_page_bytes = kv_page_bytes_per_rank * planning_rank_count;
        const uint64_t rounded =
            ((max_bytes + planning_page_bytes - 1) / planning_page_bytes) * planning_page_bytes;
        a.logical_kv_tokens = (rounded + bytes_per_token - 1) / bytes_per_token;
        if (p.parallel_plan.enabled()) {
            a.logical_kv_tokens = parallel_reservation_tokens(p,r);
            const auto group_limit = static_cast<uint64_t>(std::floor(
                config.group_kv_capacity_tokens.at(r.placement_group_id)*static_cast<long double>(config.kv_admission_watermark)));
            if (a.logical_kv_tokens > group_limit) throw std::runtime_error("PARALLEL_KV_REQUEST_TOO_LARGE: "+id);
        }
        if (incremental) {
            const auto block = config.incremental_block_tokens;
            if ((max_context - 1) / block >= admission_limit / block)
                throw std::runtime_error("DENSE_KV_REQUEST_TOO_LARGE: " + id);
        }
        if (a.logical_kv_tokens > admission_limit)
            throw std::runtime_error("DENSE_KV_REQUEST_TOO_LARGE: " + id);
        if (r.automatic_prefix_cache && !p.parallel_plan.enabled()) {
            const auto extra_tokens = (kv.page_size_bytes + bytes_per_token - 1) / bytes_per_token;
            prefix_tail_budget[id] = extra_tokens <= admission_limit - a.logical_kv_tokens;
            if (prefix_tail_budget[id])
                a.logical_kv_tokens += extra_tokens;
        }
        reservations[id] = a.logical_kv_tokens;
        arrivals[r.arrival_time_ps].push_back(a);
    }
    if (runtime_plan.running_first_fcfs || boundary_cost.enqueue_request_ps) {
        std::map<std::string, size_t> source_order;
        for (size_t i = 0; i < trace.requests.size(); ++i)
            source_order.emplace(trace.requests[i].request_id, i);
        for (auto &[_, batch] : arrivals)
            std::sort(batch.begin(), batch.end(), [&](const auto &a, const auto &b) {
                return source_order.at(a.request_id) < source_order.at(b.request_id);
            });
    }
    if (trace.runtime_replay.enabled()) {
        std::set<std::string> active, holding_kv;
        std::map<std::pair<std::string, uint64_t>, std::string> interruptions;
        for (const auto &item : trace.runtime_interruptions)
            interruptions[{item.request_id, item.after_output_tokens}] = item.cache_policy;
        uint64_t reserved = 0;
        for (const auto &call : trace.runtime_replay.calls) {
            for (const auto &id : call.request_ids) {
                if (!active.insert(id).second)
                    continue;
                if (active.size() > config.max_active_requests)
                    throw std::runtime_error("RUNTIME_REPLAY_ACTIVE_LIMIT");
                if (holding_kv.insert(id).second) {
                    const auto amount = reservations.at(id);
                    if (amount > admission_limit - reserved)
                        throw std::runtime_error("RUNTIME_REPLAY_KV_ADMISSION_LIMIT");
                    reserved += amount;
                }
            }
            // Admission is simultaneous; completion frees capacity only after the call.
            for (const auto &id : call.request_ids) {
                const auto &request = sources.at(id);
                const bool complete = call.prefill
                                          ? call.token_end.at(id) == request.prompt_tokens &&
                                                request.decode_tokens == 1
                                          : call.token_end.at(id) == request.decode_tokens;
                const auto outputs = call.prefill
                                         ? (call.token_end.at(id) == request.prompt_tokens ? 1 : 0)
                                         : call.token_end.at(id);
                const auto interruption = interruptions.find({id, outputs});
                if (complete || interruption != interruptions.end()) {
                    active.erase(id);
                    if (complete || interruption->second == "recompute") {
                        reserved -= reservations.at(id);
                        holding_kv.erase(id);
                    }
                }
            }
        }
    }
    SimulationEventIngressBatch initial;
    for (const auto &[time, items] : arrivals) {
        (void)items;
        initial.records.push_back(event("arrival::" + std::to_string(time), std::to_string(time),
                                        "arrival", time, Boundary::Request,
                                        Origin::InferenceRuntime));
    }
    // Deterministic, length-delimited configuration identity. Evidence archives use SHA-256;
    // this local kernel key is not a cryptographic integrity claim.
    std::ostringstream identity;
    if(numeric_dense_sequence)identity<<"dense_numeric_sequence_v1:";
    identity << std::setprecision(17) << std::quoted(dense_execution_profile_json(p))
             << std::quoted(trace.engine_type) << std::quoted(trace.engine_semantic_version) << ':'
             << std::quoted(trace.policy.runtime_service_profile_id) << ':'
             << trace.policy.runtime_prefill_service_ps << ':'
             << trace.policy.runtime_decode_service_ps << ':'
             << config.max_active_requests << ':' << config.max_batch_size << ':'
             << config.kv_capacity_tokens << ':' << config.kv_admission_watermark << ':'
             << config.chunked_prefill_tokens << std::quoted(trace.policy.pressure_policy)
             << std::quoted(trace.policy.swap_endpoint) << ":" << trace.policy.swap_capacity_bytes;
    if (runtime_plan.dispatch_cost)
        identity << "|runtime-dispatch:" << trace.policy.runtime_prefill_dispatch_ps << ':'
                 << trace.policy.runtime_decode_dispatch_ps;
    if (boundary_cost.enabled())
        identity << "|request-boundary:" << std::quoted(request_boundary_cost_json(boundary_cost));
    for (const auto &feature : trace.requested_features)
        identity << std::quoted(feature);
    identity << std::quoted(runtime_interruptions_json(trace.runtime_interruptions));
    if (trace.runtime_replay.enabled())
        identity << std::quoted(runtime_replay_json(trace.runtime_replay));
    for (const auto &[id, r] : sources) {
        identity << std::quoted(id) << std::quoted(r.model_id) << ':' << r.arrival_time_ps << ':'
                 << r.prompt_tokens << ':' << r.decode_tokens << ':' << r.priority_class << ':'
                 << r.prefix_reuse_tokens << std::quoted(r.prefix_source_request_id) << ':'
                 << r.automatic_prefix_cache << std::quoted(r.kv_handoff_id)
                 << std::quoted(r.disaggregation_group_id);
        for (const auto token : r.prompt_token_ids)
            identity << ':' << token;
        identity << std::quoted(r.moe_routing_mode);
        for (const auto expert : r.observed_expert_assignments)
            identity << ':' << expert;
        for (const auto &rank : r.participants)
            identity << std::quoted(rank);
    }
    if (runtime_plan.running_first_fcfs) {
        identity << std::quoted("engine_enqueue_order_v1") << ':' << config.max_batch_tokens;
        for (const auto &[time, batch] : arrivals) {
            identity << ':' << time << ':' << batch.size();
            for (const auto &request : batch)
                identity << std::quoted(request.request_id);
        }
    }
    const auto append_map = [&](const auto &map) {
        for (const auto &[k, v] : map)
            identity << std::quoted(k) << std::quoted(v);
    };
    for (const auto &d : input.topology.devices)
        identity << std::quoted(d.device_id) << std::quoted(d.device_type)
                 << std::quoted(d.group_id) << std::quoted(d.gpu_model);
    identity << std::quoted(input.topology.topology_id);
    for (const auto &l : input.topology.links)
        identity << std::quoted(l.src_device) << std::quoted(l.dst_device)
                 << std::quoted(l.domain_id) << ':' << l.bandwidth_gbps << ':' << l.latency_us
                 << std::quoted(l.link_id);
    for (const auto &d : input.topology.domains) {
        identity << std::quoted(d.domain_id) << std::quoted(d.module_binding) << ':'
                 << static_cast<int>(d.domain_type) << ':' << static_cast<int>(d.default_fidelity)
                 << std::quoted(d.failure_policy);
        if (!d.network_type.empty())
            identity << "domain-protocol-v1:" << std::quoted(d.network_type);
        for (const auto &rank : d.member_devices)
            identity << std::quoted(rank);
    }
    for (const auto &b : input.topology.module_bindings) {
        identity << std::quoted(b.module_name) << std::quoted(b.module_version)
                 << std::quoted(b.config_profile) << ':' << static_cast<int>(b.module_kind);
        append_map(b.override_params);
    }
    append_map(input.topology.routing_policies);
    append_map(input.topology.transport_policies);
    append_map(input.topology.calibration_profiles);
    // Freeze all partition coordinates, demands and provenance, even when
    // their changes leave the event timing unchanged. Exact input bytes matter.
    if (partition_program)
        identity << "partition-program-json-v1" << std::quoted(input.execution_partition_program);
    if (trace_iteration)
        identity << "iteration-events-json-v1" << std::quoted(input.iteration_event_program);
    if (trace_kv)
        identity << "kv-events-json-v1" << std::quoted(input.kv_event_program);
    if (trace_network)
        identity << "network-events-json-v1" << std::quoted(input.network_event_program);
    uint64_t key = 14695981039346656037ULL;
    for (const unsigned char byte : identity.str()) {
        key ^= byte;
        key *= 1099511628211ULL;
    }
    DesRunConfiguration run;
    run.run_id = "dense::" + trace.trace_name;
    run.configuration_digest = "dense-v1-fnv64-" + std::to_string(key);
    if (runtime_plan.partial_boundary)
        run.stop_boundary = input.range.to_subsystem == SubsystemId::S1
                                ? Boundary::ModelExecutionCall : Boundary::ExecutionFragment;
    run.max_committed_events = runtime_plan.event_budget;
    run.max_same_time_commits = runtime_plan.event_budget;
    run.retain_completed_checkpoint = joint_checkpoint;
    std::ostringstream joint_identity;
    joint_identity << identity.str() << std::quoted(trace.trace_name)
                   << std::quoted(to_json(trace.trace_provenance))
                   << std::quoted(to_json(input.trace_provenance))
                   << static_cast<int>(input.range.from_subsystem)
                   << static_cast<int>(input.range.to_subsystem)
                   << request.enable_tail_attribution << request.enable_request_attribution
                   << request.enable_event_log;
    for (const auto &r : trace.requests)
        joint_identity << std::quoted(r.business_group_id) << std::quoted(r.burst_id)
                       << std::quoted(r.placement_group_id) << std::quoted(r.collective_type)
                       << std::quoted(r.prefill_collective_type) << std::quoted(r.decode_collective_type)
                       << r.kv_tokens << ':' << r.tp_degree;
    const auto joint_sha = Core::sha256_content(joint_identity.str());

    // The same bindings are used for both capture and restore.
    using DenseRuntime::SavedOwners;
    auto live_owners = std::tie(
            coordinator,
            machine,
            output,
            sources,
            consumed_partition_windows,
            pending_recovery,
            applied_interruptions,
            allocated,
            handoff_requests,
            prefix_sources_ready,
            prefix_index,
            current_control_event,
            prefix_results,
            prefix_tail_budget,
            swap_calls,
            swap_out_batch,
            swap_out_pending,
            swap_sequence,
            prefix_ready_inputs,
            prefix_waiting,
            calls,
            stages,
            stage_location,
            stage_dependencies,
            remaining_stages,
            stage_successors,
            completed_stages,
            buffers,
            buffer_waiters,
            buffer_ready_times,
            demand_stage,
            pending,
            demands,
            demand_call,
            demand_runtime_scopes,
            demand_runtime_request_ids,
            committed_feedback_ids,
            arrivals,
            async_results,
            async_ready_events,
            fabric_wakes,
            fabric_interventions,
            async_started,
            event_sequence,
            reservations,
            handoff_done_requests,
            pending_kv_pressure_triggers,
            active_kv_pressure_domains,
            kv_pressure_blocked_requests,
            distributed_allocated);
    const auto capture_owners = [&]() { return SavedOwners(live_owners); };
    auto restored_snapshot=request.dense_snapshot;
    if(restored_snapshot && !request.dense_snapshot_input_file.empty())throw std::runtime_error("DENSE_SNAPSHOT_AMBIGUOUS_SOURCE");
    if(!request.dense_snapshot_input_file.empty()) {
        restored_snapshot = DenseRuntime::load_snapshot(request.dense_snapshot_input_file,
            joint_sha, runtime_plan, buffer_capacities, capture_owners);
    }
    if (restored_snapshot) {
        const auto &saved = *restored_snapshot;
        if (request.dense_stop_time_ps < saved.checkpoint.logical_time_ps)
            throw std::runtime_error("DENSE_JOINT_STOP_BEFORE_SNAPSHOT");
        if (saved.identity_sha256 != joint_sha)
            throw std::runtime_error("DENSE_JOINT_SNAPSHOT_IDENTITY_MISMATCH");
        live_owners = std::any_cast<const SavedOwners &>(saved.owners);
        if(automatic_prefix)machine.rebind_prefix_callbacks(config.acquire_prefix,config.probe_prefix);
        modules.clear();
        for (const auto &[id, module] : saved.fabric)
            modules.emplace(id, module->clone_boundary_state());
        output.dense_prior_committed_events = saved.checkpoint.committed_events.size();
    }
    if (joint_checkpoint) {
        for (const auto &binding : input.topology.module_bindings) {
            if (binding.module_name != "flow_scale_up_des" && binding.module_name != "flow_scale_out_des")
                throw std::runtime_error("DENSE_JOINT_FABRIC_BACKEND_UNSUPPORTED");
            Fabric::FlowDesFabricModule probe(binding.module_name, binding.module_kind);
            const auto domain = std::find_if(input.topology.domains.begin(), input.topology.domains.end(),
                [&](const auto &d) { return d.module_binding == binding.module_name; });
            if (domain == input.topology.domains.end())
                throw std::runtime_error("DENSE_JOINT_UNUSED_BINDING_UNSUPPORTED");
            probe.load_domain_spec(*domain, binding, input.topology);
            if (probe.async_enabled())
                throw std::runtime_error("DENSE_JOINT_ASYNC_STATE_UNSUPPORTED");
        }
        run.stop_time_ps = request.dense_stop_time_ps;
        if (request.dense_max_new_events != UINT64_MAX) {
            if (request.dense_max_new_events > run.max_committed_events ||
                output.dense_prior_committed_events > run.max_committed_events - request.dense_max_new_events)
                throw std::runtime_error("DENSE_JOINT_EVENT_LIMIT_INVALID");
            run.max_committed_events = output.dense_prior_committed_events + request.dense_max_new_events;
        }
    }
    // A single conservative IPDC frontier. All other events (including
    // compute and other domains) bound lookahead, not just known injections.
    std::string window_domain;
    Fabric::NativeOnlineFabricModule *window_module = nullptr;
    std::map<uint64_t, size_t> host_times;
    for (const auto &binding : input.topology.module_bindings) {
        const auto mode = binding.override_params.find("online_mode");
        if (binding.module_name != "ue_sim_scale_out_online_des" ||
            mode == binding.override_params.end() || mode->second != "causal_batch")
            continue;
        for (const auto &domain : input.topology.domains) {
            if (domain.module_binding != binding.module_name)
                continue;
            if (!window_domain.empty())
                throw std::runtime_error("UE_SIM_SINGLE_WINDOW_DOMAIN_REQUIRED");
            window_domain = domain.domain_id;
        }
    }
    if (!window_domain.empty())
        for (const auto &record : initial.records)
            ++host_times[record.event.event_time_ps];
    ContractResult transition_failure = contract_success();
    uint64_t processed_new_events = 0;
    const auto enqueue_at_engine = [&](const std::vector<Runtime::RuntimeRequestInput> &batch,
                                        uint64_t now, const std::string &cause, DesTransition &t) {
        std::vector<Runtime::RuntimeRequestInput> ready;
        for (const auto &a : batch) {
            const auto &source = sources.at(a.request_id).prefix_source_request_id;
            if (!source.empty() && !prefix_sources_ready.count(source))
                prefix_waiting[source].push_back(a);
            else
                ready.push_back(a);
        }
        issue(advance_runtime({Runtime::RuntimeTriggerKind::RequestArrival, now, ready, "", false}),
              now, cause, t);
    };
    // Commit to the submission queue only when preparation completes. A
    // long prompt must not reserve the queue ahead of a later short one.
    const auto submit_ready = [&](Runtime::RuntimeRequestInput a, size_t index,
                                  uint64_t ready_ps, const std::string &cause, DesTransition &t) {
        const auto begin = std::max(ready_ps, enqueue_free_ps);
        const auto service = host_work_sum(boundary_cost.enqueue_request_ps,
            boundary_cost.enqueue_token_ps, a.prompt_tokens);
        enqueue_free_ps = host_work_sum(begin, service, 1);
        // The first ready submission opens a handoff. Later arrivals may
        // join it up to its deadline, but can neither delay it nor enter
        // an already issued model call. No future arrival is inspected.
        if (enqueue_free_ps > handoff_ps)
            handoff_ps = host_work_sum(enqueue_free_ps, boundary_cost.handoff_window_ps, 1);
        runtime_events.events.at(index).detail +=
            ";enqueue_wait_ps=" + std::to_string(begin - ready_ps) +
            ";enqueue_service_ps=" + std::to_string(service) +
            (boundary_cost.handoff_window_ps
                ? ";handoff_wait_ps=" + std::to_string(handoff_ps - enqueue_free_ps) : "") +
            ";ingress_ps=" + std::to_string(handoff_ps - a.arrival_time_ps);
        // Keep the FIFO key at submission time. The runtime first
        // learns about the request at the later handoff event.
        a.arrival_time_ps = enqueue_free_ps;
        auto &pending = engine_arrivals[handoff_ps];
        if (pending.empty())
            next(t, "engine_arrival", std::to_string(handoff_ps), handoff_ps,
                 Boundary::Request, Origin::InferenceRuntime, cause);
        pending.push_back(std::move(a));
    };
    const auto handler = [&](const auto &current, uint64_t) {
            ++processed_new_events;
            DesTransition t;
            const auto &e = current.event;
            const auto now = e.event_time_ps;
            current_control_event = e.event_id;
            try {
                if (e.event_kind == "fabric_service") {
                    const auto wake = fabric_wakes.at(e.event_id);
                    auto *module = modules.at(wake.domain).get();
                    if (!module->async_enabled()) throw std::runtime_error("DENSE_ASYNC_FABRIC_TYPE_INVALID");
                    auto update = module->advance_async(wake.epoch, now);
                    // Scalar service assigns the next wake ID *after* completion IDs.
                    // A silent window already reserved all of its IDs at launch.
                    const bool window = !window_domain.empty() && wake.domain == window_domain;
                    const bool reserve = window && !update.completed.empty() &&
                                         update.progress.wake_ps.has_value();
                    if (window)
                        update.progress.wake_ps.reset();
                    emit_fabric_update(std::move(update), wake.domain, now, e.event_id, t);
                    if (reserve)
                        ++event_sequence;
                    fabric_wakes.erase(e.event_id);
                } else if (e.event_kind == "fabric_capacity" || e.event_kind == "fabric_background") {
                    const auto intervention = fabric_interventions.at(e.event_id);
                    auto *module = dynamic_cast<Fabric::FlowDesFabricModule *>(modules.at(intervention.domain).get());
                    auto update = e.event_kind == "fabric_capacity"
                        ? module->change_capacity_async(intervention.value,now)
                        : module->submit_background_async("background::"+e.event_id,intervention.value,now);
                    emit_fabric_update(std::move(update),intervention.domain,now,e.event_id,t);
                    fabric_interventions.erase(e.event_id);
                } else if (e.event_kind == "parallel_dispatch") {
                    issue(advance_runtime({Runtime::RuntimeTriggerKind::SchedulerTick,now,{},"",false}),now,e.event_id,t);
                } else if (e.event_kind == "arrival") {
                    const auto &batch = arrivals.at(now);
                    for (const auto &a : batch)
                        emit_runtime(RuntimeEventKind::Arrival, a.request_id, "", now);
                    if (!boundary_cost.enabled()) {
                        enqueue_at_engine(batch, now, e.event_id, t);
                    } else if (boundary_cost.enqueue_request_ps) {
                        // Only simultaneous client arrivals share setup. The next
                        // burst can use the front end while this one is enqueuing.
                        const auto start = std::max(now, frontend_free_ps);
                        frontend_free_ps = host_work_sum(host_work_sum(start, boundary_cost.ingress_base_ps, 1),
                            boundary_cost.ingress_per_other_request_ps, batch.size() - 1);
                        auto index = runtime_events.events.size() - batch.size();
                        for (auto a : batch) {
                            auto &detail = runtime_events.events.at(index).detail;
                            detail += ";frontend_ready_ps=" + std::to_string(frontend_free_ps);
                            ++client_active_requests;
                            if (prepare_free.empty()) {
                                submit_ready(std::move(a), index++, frontend_free_ps, e.event_id, t);
                                continue;
                            }
                            auto slot = std::min_element(prepare_free.begin(), prepare_free.end());
                            const auto begin = std::max(frontend_free_ps, *slot);
                            const auto service = host_work_sum(boundary_cost.prepare_request_ps,
                                boundary_cost.prepare_token_ps, a.prompt_tokens);
                            *slot = host_work_sum(begin, service, 1);
                            detail += ";prepare_wait_ps=" + std::to_string(begin - frontend_free_ps) +
                                ";prepare_service_ps=" + std::to_string(service);
                            auto &group = prepared[*slot];
                            if (group.empty())
                                next(t, "input_prepared", std::to_string(*slot), *slot,
                                     Boundary::Request, Origin::InferenceRuntime, e.event_id);
                            group.push_back({std::move(a), index++});
                        }
                    } else if (boundary_cost.submit_all) {
                        // No scheduler tick may observe a partial client transaction.
                        // Only actual arrivals enter this buffer, never future timestamps.
                        submission.insert(submission.end(), batch.begin(), batch.end());
                        client_active_requests += batch.size();
                        if (submission.size() == trace.requests.size()) {
                            const auto base = host_work_sum(submission.front().arrival_time_ps,
                                                           boundary_cost.ingress_base_ps, 1);
                            const auto release = std::max(now, host_work_sum(base,
                                boundary_cost.ingress_per_other_request_ps, submission.size() - 1));
                            engine_arrivals.emplace(release, std::move(submission));
                            next(t, "engine_arrival", std::to_string(release), release,
                                 Boundary::Request, Origin::InferenceRuntime, e.event_id);
                        }
                    } else if (boundary_cost.ingress_batch_limit) {
                        // A busy host can accept another arrival until its
                        // last pending group is full. A closed group has a
                        // fixed release time; later arrivals cannot shift it.
                        for (const auto &a : batch) {
                            uint64_t release = 0;
                            if (engine_arrivals.empty() ||
                                engine_arrivals.rbegin()->second.size() >= boundary_cost.ingress_batch_limit) {
                                const auto idle = engine_arrivals.empty() ? now : engine_arrivals.rbegin()->first;
                                release = host_work_sum(std::max(now, idle), boundary_cost.ingress_base_ps, 1);
                            } else {
                                auto pending_group = engine_arrivals.extract(std::prev(engine_arrivals.end()));
                                release = host_work_sum(pending_group.key(),
                                                        boundary_cost.ingress_per_other_request_ps, 1);
                                pending_group.key() = release;
                                engine_arrivals.insert(std::move(pending_group));
                            }
                            auto &group = engine_arrivals[release];
                            if (group.empty() || boundary_cost.ingress_per_other_request_ps)
                                next(t, "engine_arrival", std::to_string(release), release,
                                     Boundary::Request, Origin::InferenceRuntime, e.event_id);
                            group.push_back(a);
                            ++client_active_requests;
                        }
                    } else {
                        auto arrival_index = runtime_events.events.size() - batch.size();
                        for (auto a : batch) {
                            const auto ingress_ps = host_work_sum(boundary_cost.ingress_base_ps,
                                boundary_cost.ingress_per_other_request_ps, client_active_requests);
                            const auto ready_ps = host_work_sum(now, ingress_ps, 1);
                            runtime_events.events.at(arrival_index++).detail += ";ingress_ps=" +
                                std::to_string(ingress_ps);
                            ++client_active_requests;
                            auto &entrants = engine_arrivals[ready_ps];
                            if (entrants.empty())
                                next(t, "engine_arrival", std::to_string(ready_ps), ready_ps,
                                     Boundary::Request, Origin::InferenceRuntime, e.event_id);
                            a.arrival_time_ps = ready_ps;
                            entrants.push_back(std::move(a));
                        }
                    }
                } else if (e.event_kind == "input_prepared") {
                    for (auto &item : prepared.at(now))
                        submit_ready(std::move(item.input), item.arrival_index, now, e.event_id, t);
                    prepared.erase(now);
                } else if (e.event_kind == "engine_arrival") {
                    // A stale grouped-ingress wake still closes its host timestamp.
                    if (!boundary_cost.ingress_batch_limit || engine_arrivals.count(now)) {
                        if (boundary_cost.ingress_batch_limit) {
                            for (auto &a : engine_arrivals.at(now)) {
                                a.arrival_time_ps = now;
                                grouped_engine_entry.emplace(a.request_id, now);
                            }
                        }
                        enqueue_at_engine(engine_arrivals.at(now), now, e.event_id, t);
                        engine_arrivals.erase(now);
                    }
                } else if (e.event_kind == "client_token") {
                    const auto &origin = delivery_calls.at(e.event_id);
                    emit_runtime(RuntimeEventKind::DecodeStep, e.subject_id, origin.call_id, now);
                    const auto elapsed = now - origin.engine_ready_ps;
                    const auto blocked = elapsed - origin.delivery_service_ps - origin.first_token_extra_ps
                        - origin.response_wait_ps - origin.response_service_ps - origin.write_wait_ps - origin.write_service_ps;
                    if (boundary_cost.prepare_workers)
                        runtime_events.events.back().detail +=
                            ";response_wait_ps=" + std::to_string(origin.response_wait_ps) +
                            ";response_service_ps=" + std::to_string(origin.response_service_ps) +
                            ";write_wait_ps=" + std::to_string(origin.write_wait_ps) +
                            ";write_service_ps=" + std::to_string(origin.write_service_ps);
                    runtime_events.events.back().detail += ";engine_ready_ps=" +
                        std::to_string(origin.engine_ready_ps) + ";delivery_service_ps=" +
                        std::to_string(origin.delivery_service_ps) + ";first_token_extra_ps=" +
                        std::to_string(origin.first_token_extra_ps) + ";delivery_order_wait_ps=" +
                        std::to_string(blocked);
                    delivery_calls.erase(e.event_id);
                } else if (e.event_kind == "client_complete") {
                    if (last_token_delivery.erase(e.subject_id) != 1)
                        throw std::runtime_error("REQUEST_BOUNDARY_DUPLICATE_COMPLETION");
                    emit_runtime(RuntimeEventKind::Complete, e.subject_id, "", now);
                } else if (e.event_kind == "runtime_dispatch_complete") {
                    for (const auto &intent : stages.at(e.subject_id))
                        if (stage_dependencies.at(intent.fragment.fragment_id) == 0)
                            schedule_ready_stage(t, intent.fragment.fragment_id, now, e.event_id);
                } else if (e.event_kind == "stage_ready") {
                    const auto &[call, index] = stage_location.at(e.subject_id);
                    if (!buffer_ready_times.emplace(e.subject_id, now).second)
                        throw std::runtime_error("EXECUTION_BUFFER_READY_DUPLICATED");
                    BufferWait waiting{e.subject_id, e.event_id, now};
                    if (buffers.acquire(e.subject_id, stages.at(call).at(index).buffer_outputs))
                        grant_buffer(waiting, now, "", t);
                    else
                        buffer_waiters.push_back(std::move(waiting));
                } else if (e.event_kind == "buffer_grant") {
                    next(t, "stage_submit", e.subject_id, now, Boundary::ExecutionFragment,
                         Origin::ExecutionSemantics, e.event_id);
                } else if (e.event_kind == "stage_submit") {
                    const auto &[call, index] = stage_location.at(e.subject_id);
                    auto &intent = stages.at(call).at(index);
                    intent.event_time_ps = now;
                    if (intent.device_task)
                        intent.device_task->ready_time_ps = now;
                    if (intent.kv_operation)
                        intent.kv_operation->event_time_ps = now;
                    if (intent.collective_operation)
                        intent.collective_operation->ready_time_ps = now;
                    if (intent.collective_operation)
                        Fabric::select_whole_group(input.topology, *intent.collective_operation);
                    const auto step = coordinator.submit_resource_intent(intent);
                    append(step);
                    const auto phase = calls.at(call).phase;
                    const auto phase_label = phase == Runtime::ModelCallPhase::Prefill
                        ? "prefill"
                        : (swap_calls.count(call)
                            ? (swap_calls.at(call).second ? "kv_swap_out" : "kv_swap_in")
                            : (handoff_requests.count(call) ? "kv_handoff" :
                               (phase == Runtime::ModelCallPhase::Mixed ? "mixed" : "decode")));
                    // Persist generated partition identity and analytical demand for audit/export.
                    for (size_t i = report.operations.size() - step.operations.size();
                         i < report.operations.size(); ++i) {
                        auto &op = report.operations[i];
                        op.attributes["execution_phase"] = phase_label;
                        if (intent.device_task) {
                            op.attributes["device_scope"] = p.explicit_rank_execution
                                ? "explicit_tp_rank"
                                : (partition_program ? "explicit_placement"
                                                     : "homogeneous_tp_rank_representative");
                        }
                        if (compact_operation_evidence)
                            continue;
                        if (const auto declared = command_identities.find(e.subject_id);
                            declared != command_identities.end()) {
                            op.attributes["device_command_source_id"] = device_commands->source_id;
                            op.attributes["device_command_source_mode"] = device_commands->source_mode;
                            op.attributes["device_command_cost_boundary"] = "matrix_kernel_only";
                            op.attributes["device_command_implementation"] = declared->second.implementation;
                            op.attributes["device_command_logical_operation_id"] = declared->second.logical_operation_id;
                        }
                        if (const auto submitted = host_submissions.find(e.subject_id);
                            submitted != host_submissions.end()) {
                            const auto &host = submitted->second;
                            op.attributes["runtime_submission_profile_id"] = host_work->source_id;
                            op.attributes["runtime_submission_scope"] = host_work->scope;
                            op.attributes["runtime_submission_start_ps"] = std::to_string(host.start_ps);
                            op.attributes["runtime_submission_ready_time_ps"] = std::to_string(host.ready_ps);
                            op.attributes["host_logical_operation_id"] = host.logical_operation_id;
                            op.attributes["host_logical_dispatch_ps"] = std::to_string(host.logical_dispatch_ps);
                            op.attributes["host_command_submit_ps"] = std::to_string(host.command_submit_ps);
                        }
                        if (buffered) {
                            op.attributes["execution_buffer_ready_time_ps"] =
                                std::to_string(buffer_ready_times.at(e.subject_id));
                            op.attributes["execution_buffer_wait_ps"] =
                                std::to_string(now - buffer_ready_times.at(e.subject_id));
                            for (const auto &output : intent.buffer_outputs) {
                                op.attributes["buffer_output_bytes::" + output.pool_id] =
                                    std::to_string(output.bytes);
                                op.attributes["buffer_capacity_bytes::" + output.pool_id] =
                                    std::to_string(buffer_capacities.at(output.pool_id));
                                if (intent.device_task &&
                                    (intent.device_task->kernel_family == "attention_splitkv_partial" ||
                                     (intent.device_task->source_operation_kind == "store" &&
                                      !intent.device_task->source_program_sha256.empty()))) {
                                    std::ostringstream ids;ids<<'[';bool comma=false;
                                    for(const auto &consumer:output.consumer_fragment_ids) {
                                        if(comma)ids<<',';
                                        comma=true;ids<<'"'<<escape_json_string(consumer)<<'"';
                                    }
                                    ids<<']';op.attributes["buffer_consumer_fragment_ids::"+output.pool_id]=ids.str();
                                    op.attributes["output_buffer_release_rule"]="all_consumers_complete";
                                    const auto selected=std::find_if(p.tilelang_kernels.begin(),p.tilelang_kernels.end(),[&](const auto &s){return s.id==intent.device_task->source_selection_id;});
                                    if(selected!=p.tilelang_kernels.end() && selected->output_admission_policy=="safe_window_v1") {
                                        std::ostringstream gates;gates<<'[';bool separator=false;
                                        for(const auto &parent:intent.scheduling_dependency_fragment_ids) {
                                            if(separator)gates<<',';
                                            separator=true;gates<<'"'<<escape_json_string(parent)<<'"';
                                        }
                                        gates<<']';op.attributes["output_admission_policy"]="safe_window_v1";
                                        op.attributes["output_admission_dependency_fragment_ids"]=gates.str();
                                    }
                                }
                                op.attributes["buffer_occupied_bytes::" + output.pool_id] =
                                    std::to_string(buffers.used(output.pool_id));
                            }
                        }
                        if (p.explicit_rank_execution && !p.parallel_plan.enabled() && intent.device_task) {
                            const auto &rank_group = multirank_pd &&
                                                      calls.at(call).phase != Runtime::ModelCallPhase::Prefill
                                ? p.pd_decode_devices : participants;
                            const auto rank = std::find(rank_group.begin(), rank_group.end(),
                                                        intent.device_task->placement_id);
                            if (rank == rank_group.end())
                                throw std::runtime_error("DENSE_RANK_PLACEMENT_INVALID: " +
                                                         intent.device_task->placement_id);
                            op.attributes["tp_rank"] =
                                std::to_string(std::distance(rank_group.begin(), rank));
                            op.attributes["tp_degree"] = std::to_string(tp);
                            op.attributes["tensor_coordinate_space"] = "rank_local";
                        }
                        if (p.parallel_plan.enabled()) {
                            const auto& source=sources.at(calls.at(call).request_ids.front());
                            op.attributes["parallel_replica"]=parallel_replica(p,source).replica_id;
                            if(!op.attributes.count("pipeline_stage")) {
                                const auto& stage=parallel_stage(p,source,intent.fragment.operation_kind+"|"+intent.fragment.fragment_id.substr(call.size()));
                                op.attributes["pipeline_stage"]=stage.stage_id;
                            }
                            op.attributes["pipeline_degree"]=std::to_string(p.parallel_plan.replicas.front().stages.size());
                            op.attributes["data_parallel_degree"]=std::to_string(p.parallel_plan.replicas.size());
                        }
                        if(numeric_dense_sequence)op.attributes["des_same_time_tie_policy"]="origin_then_numeric_creation_sequence_v1";
                        op.attributes["model_execution_call_id"] = call;
                        if (takeover_committed) {
                            op.attributes["replaced_device_id"] = runtime_plan.failover->failed_device;
                            op.attributes["standby_device_id"] = runtime_plan.failover->standby_device;
                            op.attributes["takeover_attempts"] = std::to_string(takeover_attempts);
                        }
                        op.attributes["recompute"] = calls.at(call).recompute ? "true" : "false";
                        op.attributes["batch_id"] = calls.at(call).batch_id;
                        op.attributes["iteration_id"] = calls.at(call).iteration_id;
                        op.attributes["partition_reference"] = intent.fragment.partition_reference;
                        if (partition_program) {
                            op.attributes["partition_program_id"] = partition_program->program_id;
                            const auto &evidence = intent.fragment.partition_evidence;
                            op.attributes["partition_source_kind"] =
                                Execution::to_string(intent.fragment.partition_source_kind);
                            op.attributes["partition_source_mode"] = evidence.source_mode;
                            op.attributes["partition_source_id"] = evidence.source_id;
                            op.attributes["partition_generation_method"] =
                                evidence.generation_method;
                            op.attributes["partition_calibration_level"] =
                                evidence.calibration_level;
                            op.attributes["partition_allowed_claim_scope"] =
                                evidence.allowed_claim_scope;
                            const auto field_json = [](const std::vector<std::string> &fields) {
                                std::ostringstream out;
                                out << '[';
                                for (size_t j = 0; j < fields.size(); ++j) {
                                    if (j)
                                        out << ',';
                                    out << '\"' << escape_json_string(fields[j]) << '\"';
                                }
                                out << ']';
                                return out.str();
                            };
                            op.attributes["partition_observed_fields"] =
                                field_json(evidence.observed_fields);
                            op.attributes["partition_inferred_fields"] =
                                field_json(evidence.inferred_fields);
                        }
                        op.attributes["state_solver"]="DES";
                        op.attributes["service_solver"]=intent.device_task ? "Analytical_cost_or_Profile" :
                            (intent.kv_operation ? "DES_page_state" : "DES_collective_dependencies");
                        op.attributes["modeling_granularity"] =
                            intent.fragment.modeling_granularity;
                        // Record the provenance of the demand actually consumed by this
                        // operation, separately from its execution partition's provenance.
                        const TraceEventEvidence *resource_evidence = nullptr;
                        const auto &model_call = calls.at(call);
                        const auto &request_id = intent.fragment.request_id;
                        const auto begin = model_call.token_begin.find(request_id);
                        const auto end = model_call.token_end.find(request_id);
                        if (begin != model_call.token_begin.end() &&
                            end != model_call.token_end.end()) {
                            const PartitionWindowKey window{
                                request_id, model_call.is_prefill(request_id),
                                begin->second, end->second};
                            if (trace_kv && intent.kv_operation &&
                                trace_kv->required_resident_bytes.count(window) != 0U) {
                                resource_evidence = &trace_kv->evidence;
                                op.attributes["resource_event_role"] = "kv_cache";
                            } else if (trace_network && intent.collective_operation &&
                                       trace_network->demands.count(TraceFlowKey{
                                           window, intent.fragment.local_partition_id}) != 0U) {
                                resource_evidence = &trace_network->evidence;
                                op.attributes["resource_event_role"] = "network_flow";
                            }
                        }
                        if (resource_evidence) {
                            op.attributes["resource_event_source_mode"] =
                                resource_evidence->source_mode;
                            op.attributes["resource_event_source_id"] =
                                resource_evidence->source_id;
                            op.attributes["resource_event_calibration_level"] =
                                resource_evidence->calibration_level;
                            op.attributes["resource_event_allowed_claim_scope"] =
                                resource_evidence->allowed_claim_scope;
                            op.attributes["resource_event_generation_method"] =
                                resource_evidence->generation_method;
                            const auto fields_json = [](const std::vector<std::string> &fields) {
                                std::ostringstream out;
                                out << '[';
                                for (size_t j = 0; j < fields.size(); ++j) {
                                    if (j)
                                        out << ',';
                                    out << '"' << escape_json_string(fields[j]) << '"';
                                }
                                out << ']';
                                return out.str();
                            };
                            op.attributes["resource_event_observed_fields"] =
                                fields_json(resource_evidence->observed_fields);
                            op.attributes["resource_event_inferred_fields"] =
                                fields_json(resource_evidence->inferred_fields);
                        }
                        if (trace_iteration) {
                            const auto &evidence = trace_iteration->evidence;
                            op.attributes["iteration_event_source_mode"] = evidence.source_mode;
                            op.attributes["iteration_event_source_id"] = evidence.source_id;
                            op.attributes["iteration_event_calibration_level"] =
                                evidence.calibration_level;
                            op.attributes["iteration_event_allowed_claim_scope"] =
                                evidence.allowed_claim_scope;
                            op.attributes["iteration_event_generation_method"] =
                                evidence.generation_method;
                            const auto fields_json = [](const std::vector<std::string> &fields) {
                                std::ostringstream out;
                                out << '[';
                                for (size_t j = 0; j < fields.size(); ++j) {
                                    if (j)
                                        out << ',';
                                    out << '"' << escape_json_string(fields[j]) << '"';
                                }
                                out << ']';
                                return out.str();
                            };
                            op.attributes["iteration_event_observed_fields"] =
                                fields_json(evidence.observed_fields);
                            op.attributes["iteration_event_inferred_fields"] =
                                fields_json(evidence.inferred_fields);
                        }
                        op.attributes["local_partition_id"] = intent.fragment.local_partition_id;
                        op.attributes["resource_owner_request_id"] = intent.fragment.request_id;
                        op.attributes["data_request_id"] = intent.fragment.data_request_id.empty()
                                                               ? intent.fragment.request_id
                                                               : intent.fragment.data_request_id;
                        const auto coordinate_json = [](const std::vector<uint64_t> &values) {
                            std::ostringstream result;
                            result << '[';
                            for (size_t j = 0; j < values.size(); ++j) {
                                if (j)
                                    result << ',';
                                result << values[j];
                            }
                            result << ']';
                            return result.str();
                        };
                        op.attributes["data_token_indices"] =
                            coordinate_json(intent.fragment.data_token_indices);
                        op.attributes["expert_assignments"] =
                            coordinate_json(intent.fragment.expert_assignments);
                        if (p.moe_des.enabled) {
                            op.attributes["routing_rule"] = p.moe_des.routing_rule;
                            op.attributes["moe_execution_strategy"] = p.moe_des.execution_strategy;
                            if (p.moe_des.execution_strategy == "vllm06_fused_tp1_v1") {
                                if (p.moe_des.fused_block_size_by_max_rows.empty())
                                    op.attributes["fused_block_size_m"] =
                                        std::to_string(p.moe_des.fused_block_size_m);
                                else if (intent.device_task &&
                                         intent.device_task->kernel_family == "moe_grouped_matmul")
                                    op.attributes["fused_block_size_m"] =
                                        std::to_string(intent.device_task->matrix_m);
                                op.attributes["fused_chunk_tokens"] = std::to_string(p.moe_des.fused_chunk_tokens);
                                op.attributes["execution_cost_scope"] = "uncalibrated_grouped_model";
                            }
                            if (p.moe_des.expert_capacity_tokens) {
                                op.attributes["expert_capacity_tokens"] =
                                    std::to_string(p.moe_des.expert_capacity_tokens);
                                op.attributes["capacity_overflow_policy"] =
                                    p.moe_des.capacity_overflow_policy;
                                op.attributes["expert_capacity_scope"] = "model_call_layer";
                            }
                        }
                        op.attributes["tensor_shape"] =
                            coordinate_json(intent.fragment.tensor_shape);
                        op.attributes["tensor_offset"] =
                            coordinate_json(intent.fragment.tensor_offset);
                        op.attributes["tensor_extent"] =
                            coordinate_json(intent.fragment.tensor_extent);

                        std::ostringstream dependency_json;
                        dependency_json << '[';
                        for (size_t dep = 0; dep < intent.fragment.dependency_fragment_ids.size();
                             ++dep) {
                            if (dep)
                                dependency_json << ',';
                            dependency_json
                                << '\"'
                                << escape_json_string(intent.fragment.dependency_fragment_ids[dep])
                                << '\"';
                        }
                        dependency_json << ']';
                        op.attributes["dependency_fragment_ids"] = dependency_json.str();
                        op.attributes["data_begin_token"] =
                            std::to_string(intent.fragment.data_begin_token);
                        op.attributes["data_end_token"] =
                            std::to_string(intent.fragment.data_end_token);
                        std::string batch_requests;
                        for (const auto &id : calls.at(call).request_ids) {
                            if (!batch_requests.empty())
                                batch_requests += ",";
                            batch_requests += id;
                        }
                        op.attributes["request_ids"] = batch_requests;
                        const bool fused_batch_device = intent.device_task &&
                            (p.moe_des.execution_strategy == "vllm06_fused_tp1_v1" ||
                             !intent.device_task->source_program_sha256.empty()) &&
                            calls.at(call).request_ids.size() > 1;
                        op.attributes["request_attribution"] =
                            (intent.collective_operation && calls.at(call).request_ids.size() > 1) ||
                                    fused_batch_device ? "shared" : "exclusive";
                        if (fused_batch_device) {
                            // The first request remains a contract correlation anchor,
                            // not an exclusive data or service-cost owner.
                            op.attributes["resource_correlation_request_id"] = intent.fragment.request_id;
                            op.attributes["resource_owner_request_id"] = "";
                            op.attributes["data_request_id"] = "";
                        }
                        op.attributes["tp_degree"] = std::to_string(tp);
                        if (intent.device_task) {
                            op.attributes["flop_count"] =
                                std::to_string(intent.device_task->flop_count);
                            op.attributes["memory_bytes"] =
                                std::to_string(intent.device_task->memory_bytes);
                        }
                    }
                    schedule_demands(step, call, e.subject_id, now, e.event_id, t);
                    if (pending[e.subject_id] == 0) {
                        uint64_t finish = now;
                        // Call completion also carries the slowest sibling's finish. Each
                        // fragment must retire on its own feedback; remaining_stages
                        // joins them at the call boundary, preserving the critical rank.
                        for (const auto &f : step.feedback)
                            if (f.kind != ResourceFeedbackKind::ModelExecutionCallCompleted)
                                finish = std::max(finish, f.event_time_ps);
                        next(t, "stage_complete", e.subject_id, finish, Boundary::ExecutionFragment,
                             Origin::ExecutionSemantics, e.event_id);
                    }
                } else if (e.event_kind == "network_ready" && uses_proxy(demands.at(e.subject_id))) {
                    const auto &demand = demands.at(e.subject_id);
                    const auto location = stage_location.at(demand_stage.at(e.subject_id));
                    const auto &fragment = stages.at(location.first).at(location.second).fragment;
                    const auto channel = proxy->channels.find(fragment.local_partition_id);
                    if (channel == proxy->channels.end())
                        throw std::runtime_error("DENSE_NETWORK_PROXY_CHANNEL_UNDECLARED");
                    const ProxyChannelKey key{channel->second, demand.contract.source_endpoint,
                                              demand.contract.destination_endpoint};
                    auto &state = proxy_channels[key];
                    if (state.credits_in_use < proxy->channel_credits)
                        post_proxy_transfer(t, key, e.subject_id, now, e.event_id, {});
                    else
                        state.waiting.emplace_back(e.subject_id, e.event_id);
                } else if (e.event_kind == "network_wire_complete") {
                    if (!in_flight_proxy.count(e.subject_id))
                        throw std::runtime_error("DENSE_NETWORK_PROXY_WIRE_WITHOUT_POST");
                    next(t, "network_complete", e.subject_id,
                         proxy_time(demands.at(e.subject_id), now, proxy->completion_service_ps),
                         Boundary::CommunicationDemand, Origin::NetworkHardwareResources, e.event_id);
                } else if (e.event_kind == "network_ready" || e.event_kind == "network_result_ready" ||
                           e.event_kind == "network_proxy_posted") {
                    const auto &demand = demands.at(e.subject_id);
                    const auto* domain=runtime_plan.select_network_domain(demand.contract.source_endpoint,demand.contract.destination_endpoint);
                    if(!domain)throw std::runtime_error("DENSE_FABRIC_DOMAIN_MISSING");
                    auto found = modules.find(domain->domain_id);
                    if (found == modules.end()) {
                        const auto binding =
                            std::find_if(input.topology.module_bindings.begin(),
                                         input.topology.module_bindings.end(), [&](const auto &b) {
                                             return b.module_name == domain->module_binding;
                                         });
                        if (binding == input.topology.module_bindings.end())
                            throw std::runtime_error("DENSE_FABRIC_BINDING_MISSING");
                        auto module =
                            Fabric::FabricRegistry::instance().create(binding->module_name);
                        if (!module)
                            throw std::runtime_error("DENSE_FABRIC_MODULE_MISSING");
                        module->load_domain_spec(*domain, *binding, input.topology);
                        std::string reason;
                        if (!module->validate_domain_spec(reason) ||
                            (module->fidelity_level() != Fabric::FidelityLevel::DES &&
                             !(module->module_id()=="verilator_credit_link_online_cycle" && module->async_enabled())))
                            throw std::runtime_error("DENSE_FABRIC_DES_REQUIRED: " + reason);
                        if (!window_domain.empty() && domain->domain_id == window_domain) {
                            window_module = dynamic_cast<Fabric::NativeOnlineFabricModule *>(module.get());
                            if (!window_module || !window_module->causal_batch())
                                throw std::runtime_error("UE_SIM_WINDOW_BINDING_MISMATCH");
                        }
                        found = modules.emplace(domain->domain_id, std::move(module)).first;
                    }
                    const auto &call = demand_call.at(e.subject_id);
                    std::vector<std::string> runtime_request_ids;
                    if (!demand.data_request_id.empty() &&
                        sources.find(demand.data_request_id) != sources.end()) {
                        runtime_request_ids.push_back(demand.data_request_id);
                    } else {
                        runtime_request_ids = calls.at(call).request_ids;
                    }
                    std::set<std::string> placement_groups;
                    bool has_unplaced_request = false;
                    for (const auto &request_id : runtime_request_ids) {
                        const auto source = sources.find(request_id);
                        if (source == sources.end())
                            continue;
                        if (source->second.placement_group_id.empty()) {
                            has_unplaced_request = true;
                        } else {
                            placement_groups.insert(source->second.placement_group_id);
                        }
                    }
                    std::vector<std::string> runtime_scopes;
                    runtime_scopes.reserve(placement_groups.size() +
                                           (has_unplaced_request ? 1 : 0));
                    if (has_unplaced_request)
                        runtime_scopes.push_back("");
                    for (const auto &placement_group : placement_groups)
                        runtime_scopes.push_back("domain:" + placement_group);
                    demand_runtime_request_ids[e.subject_id] = runtime_request_ids;
                    demand_runtime_scopes[e.subject_id] = std::move(runtime_scopes);
                    const auto &network_fragment =
                        stages.at(stage_location.at(demand_stage.at(e.subject_id)).first)
                            .at(stage_location.at(demand_stage.at(e.subject_id)).second)
                            .fragment;
                    Fabric::TransferRequest transfer;
                    transfer.request_id = demand.data_request_id.empty()
                                              ? calls.at(call).request_ids.front()
                                              : demand.data_request_id;
                    transfer.collective_id = demand.contract.resource_operation_id;
                    transfer.phase_id = demand.contract.demand_id;
                    transfer.collective_type = demand.collective_type;
                    transfer.collective_role =
                        demand.kv_handoff ? "kv_handoff" : demand.source_module;
                    transfer.qos_class = demand.kv_handoff ? "kv_handoff"
                        : calls.at(call).phase == Runtime::ModelCallPhase::Prefill ? "prefill"
                        : calls.at(call).phase == Runtime::ModelCallPhase::Decode ? "decode" : "router";
                    transfer.algorithm_hint = demand.algorithm_hint;
                    transfer.concurrent_streams = demand.concurrent_streams;
                    transfer.concurrent_flow_count =
                        static_cast<size_t>(std::max<uint64_t>(1, demand.concurrent_flow_count));
                    transfer.collective_rounds =
                        static_cast<size_t>(std::max<uint64_t>(1, demand.collective_rounds));
                    transfer.src_endpoints = {demand.contract.source_endpoint};
                    transfer.dst_endpoints = {demand.contract.destination_endpoint};
                    transfer.message_bytes = demand.contract.bytes;
                    transfer.participant_count = 2;
                    Fabric::bind_whole_group(transfer, demand.whole_group, *domain);
                    Fabric::ExecutionContext context;
                    context.logical_time_ps = now;
                    context.request_id = transfer.request_id;
                    auto *flow_module = dynamic_cast<Fabric::FlowDesFabricModule *>(found->second.get());
                    if (flow_module) flow_module->bind_endpoint(transfer);
                    const auto preflight_failure = found->second->preflight_transfer(transfer);
                    if (!preflight_failure.empty()) {
                        if (preflight_failure == "route_unavailable") {
                            throw std::runtime_error("DENSE_FABRIC_PATH_REQUIRED: " +
                                                     preflight_failure);
                        }
                        throw std::runtime_error("DENSE_FABRIC_PREFLIGHT_FAILED: " +
                                                 preflight_failure);
                    }
                    auto *sue_module = dynamic_cast<Fabric::SueFabricModule *>(found->second.get());
                    const bool async = found->second->async_enabled();
                    if (async && in_flight_proxy.count(e.subject_id))
                        throw std::runtime_error("DENSE_NETWORK_PROXY_ASYNC_FABRIC_UNSUPPORTED");
                    if (async && e.event_kind == "network_ready") {
                        if (!async_ready_events.emplace(e.subject_id,e.event_id).second)
                            throw std::runtime_error("DENSE_NETWORK_SUBMITTED_TWICE");
                        if (flow_module && async_started.insert(domain->domain_id).second) {
                            const auto schedule = [&](const auto &changes, const std::string &kind) {
                                for (const auto &[offset,value] : changes) {
                                    if (now > std::numeric_limits<uint64_t>::max()-offset)
                                        throw std::overflow_error("DENSE_FABRIC_INTERVENTION_OVERFLOW");
                                    next(t,kind,domain->domain_id,now+offset,
                                         Boundary::CommunicationDemand,Origin::NetworkHardwareResources,e.event_id);
                                    fabric_interventions.emplace(t.emitted_events.back().event.event_id,
                                        FabricIntervention{domain->domain_id,value});
                                }
                            };
                            schedule(flow_module->capacity_changes(),"fabric_capacity");
                            schedule(flow_module->background_arrivals(),"fabric_background");
                        }
                        emit_fabric_update(found->second->submit_async(transfer,now),domain->domain_id,now,e.event_id,t);
                        if (window_module && found->second.get() == window_module)
                            ++event_sequence; // virtual scalar wake for this submission
                    } else {
                    const auto result = async ? async_results.at(e.subject_id)
                                              : found->second->execute_transfer(transfer, context);
                    if (Fabric::is_fatal_transfer_failure(result.fallback_reason) ||
                        (!async && result.start_time_ps < now) || result.finish_time_ps < result.start_time_ps)
                        throw std::runtime_error("DENSE_FABRIC_EXECUTION_FAILED: " +
                                                 result.fallback_reason);
                    // A DES label alone is not route evidence: legacy generic
                    // modules accept transfers without inspecting topology links.
                    const auto &path = result.actual_path;
                    if (takeover_committed &&
                        std::find(path.begin(), path.end(), runtime_plan.failover->failed_device) != path.end())
                        throw std::runtime_error("RANK_FAILOVER_RETIRED_DEVICE_IN_PATH");
                    if (path.empty() || path.front() != demand.contract.source_endpoint ||
                        path.back() != demand.contract.destination_endpoint)
                        throw std::runtime_error("DENSE_FABRIC_PATH_REQUIRED");
                    for (size_t hop = 1; hop < path.size(); ++hop) {
                        const auto member = [&](const std::string &id) {
                            return std::find(domain->member_devices.begin(),
                                             domain->member_devices.end(),
                                             id) != domain->member_devices.end();
                        };
                        const bool linked =
                            std::any_of(input.topology.links.begin(), input.topology.links.end(),
                                        [&](const auto &link) {
                                            return (link.domain_id.empty() ||
                                                    link.domain_id == domain->domain_id) &&
                                                   ((link.src_device == path[hop - 1] &&
                                                     link.dst_device == path[hop]) ||
                                                    (link.dst_device == path[hop - 1] &&
                                                     link.src_device == path[hop]));
                                        });
                        if (!member(path[hop - 1]) || !member(path[hop]) || !linked)
                            throw std::runtime_error("DENSE_FABRIC_PATH_INVALID");
                    }
                    Fabric::ExecutionRecord r;
                    const auto &members = calls.at(call).request_ids;
                    // A shared transfer has no exclusive request owner. Preserve
                    // global/domain costs, but do not invent per-request shares.
                    r.request_id = !demand.data_request_id.empty() || members.size() == 1
                                       ? transfer.request_id
                                       : "";
                    r.collective_id = transfer.collective_id;
                    r.phase_id = transfer.phase_id;
                    r.collective_algorithm = transfer.algorithm_hint;
                    r.collective_rounds = transfer.collective_rounds;
                    r.participant_count = transfer.participant_count;
                    r.resource_annotations = result.backend_annotations;
                    r.module_id = found->second->module_id();
                    r.domain_id = domain->domain_id;
                    r.module_kind = Fabric::to_string(found->second->module_kind());
                    r.fidelity_level = "des";
                    r.release_time_ps = async ? result.start_time_ps : now;
                    r.start_time_ps = result.start_time_ps;
                    r.finish_time_ps = result.finish_time_ps;
                    r.queue_delay_ps = result.queue_delay_ps;
                    r.serialization_delay_ps = result.serialization_delay_ps;
                    r.congestion_delay_ps = result.congestion_delay_ps;
                    r.service_busy_time_ps = result.service_busy_time_ps;
                    r.elapsed_time_includes_queue_delay = result.elapsed_time_includes_queue_delay;
                    r.has_service_busy_time = result.has_service_busy_time;
                    r.actual_path = result.actual_path;
                    r.link_endpoints = result.link_endpoints;
                    r.execution_events = result.execution_events;
                    r.retransmission_count = result.retransmission_count;
                    r.flow_control_stall_count = result.flow_control_stall_count;
                    copy_profile_lineage(result, r);
                    if (!compact_operation_evidence) {
                        std::ostringstream member_json;
                        member_json << "[";
                        for (size_t member = 0; member < members.size(); ++member) {
                            if (member > 0)
                                member_json << ",";
                            member_json << "\"" << escape_json_string(members[member]) << "\"";
                        }
                        member_json << "]";
                        r.resource_annotations["batch_request_ids"] = member_json.str();
                        r.resource_annotations["request_attribution"] =
                            !demand.data_request_id.empty() || members.size() == 1
                                ? "single_request"
                                : "shared_unallocated";
                        r.resource_annotations["data_request_id"] = demand.data_request_id;
                    }
                    r.resource_annotations["bytes"] = std::to_string(demand.contract.bytes);
                    if (async && flow_module) {
                        auto &fields = r.resource_annotations;
                        if (transfer.endpoint_path != Fabric::EndpointPath::Unspecified) {
                            fields["service_mode"] = "endpoint_des";
                            fields["shared_resource_id"] = domain->domain_id + "::issuer::" + transfer.endpoint_issuer;
                            fields["endpoint_issuer"] = transfer.endpoint_issuer;
                            fields["endpoint_operation"] = transfer.collective_type;
                            fields["endpoint_path"] = transfer.endpoint_path == Fabric::EndpointPath::Sm ? "sm" : "copy";
                            fields["endpoint_access"] = transfer.endpoint_issuer == path.front() ? "write" : "read";
                            fields["endpoint_protocol"] = transfer.endpoint_protocol;
                            fields["endpoint_service_cap_ps"] = std::to_string(transfer.isolated_service_ps);
                        } else {
                            fields["service_mode"] = "shared_link_async";
                            fields["shared_resource_id"] = domain->domain_id + "::shared_service";
                        }
                        r.resource_annotations["shared_service_excess_ps"] = std::to_string(static_cast<uint64_t>(result.resource_usage.at("shared_service_excess_ps")));
                        r.resource_annotations["shared_service_excess_scope"] = "elapsed_service_minus_initial_solo_cost; capacity_and_competition_residual_not_blocked_queue_time";
                    }
                    if (async && sue_module) {
                        r.resource_annotations["service_mode"] = "native_sue_online_step";
                        r.resource_annotations["queue_breakdown_observed"] = "false";
                        if (result.resource_usage.count("native_qos_classification_applied")) {
                            r.resource_annotations["native_qos_classification_applied"] = "1";
                            r.resource_annotations["qos_class"] = transfer.qos_class;
                        }
                        if(result.resource_usage.count("native_two_switch_chain")){
                            r.resource_annotations["native_topology"]="two_switch_chain_v1";
                            r.resource_annotations["native_physical_hops"]=std::to_string(static_cast<uint64_t>(result.resource_usage.at("native_physical_hops")));
                        }
                        if(result.resource_usage.count("native_timing_observed")){
                            r.resource_annotations["native_timing_scope"]="last_delivery_operational_path_and_separate_protocol_terminal";
                            for(const auto& [key,value]:result.resource_usage)if(key.rfind("native_timing_",0)==0||key.rfind("native_vc_gate_",0)==0||key.rfind("native_wait_link_",0)==0)r.resource_annotations[key]=std::to_string(static_cast<uint64_t>(value));
                        }
                        if(result.resource_usage.count("native_llr_acknowledged_completion")){
                            r.resource_annotations["completion_semantics"]=result.resource_usage.count("native_llr_per_flow_ack")?"payload_and_actual_native_llr_flow_confirmed":"payload_and_actual_native_llr_ack_processed";
                            r.resource_annotations["retransmission_scope"]=result.resource_usage.count("native_llr_per_flow_ack")?"native_physical_frame_owner_mentions_over_both_hops":"native_physical_data_frames_over_both_hops";
                            for(const auto& [key,value]:result.resource_usage)if(key.rfind("native_llr_",0)==0)r.resource_annotations[key]=std::to_string(static_cast<uint64_t>(value));
                        }
                        const auto vc = result.resource_usage.find("native_virtual_channel");
                        if (vc != result.resource_usage.end()) r.resource_annotations["native_virtual_channel"] = std::to_string(static_cast<uint64_t>(vc->second));
                        for(const auto& [key,value]:result.resource_usage)if(key=="native_switch_plane"||key=="native_switch_count"||key=="native_port_count"||key.rfind("native_port_",0)==0||key.rfind("native_physical_link_logical_bytes::",0)==0)r.resource_annotations[key]=std::to_string(static_cast<uint64_t>(value));
                    }
                    r.resource_annotations["model_execution_call_id"] = call;
                    r.resource_annotations["source_module"] = demand.source_module;
                    if (demand.source_module == "kv_cache") {
                        r.resource_annotations["transfer_purpose"] = demand.transfer_purpose;
                        r.resource_annotations["pd_handoff_id"] = demand.pd_handoff_id;
                        r.resource_annotations["pd_disaggregation_group_id"] =
                            demand.disaggregation_group_id;
                        r.resource_annotations["source_rank_id"] = demand.source_rank_id;
                        r.resource_annotations["destination_rank_id"] = demand.destination_rank_id;
                        r.resource_annotations["source_device_id"] = demand.source_device_id;
                        r.resource_annotations["destination_device_id"] = demand.destination_device_id;
                        r.resource_annotations["source_device_profile_id"] = demand.source_device_profile_id;
                        r.resource_annotations["destination_device_profile_id"] = demand.destination_device_profile_id;
                    }
                    r.resource_annotations["claim_scope"] = "uncalibrated_model_prediction";
                    if (in_flight_proxy.count(e.subject_id)) {
                        r.resource_annotations["proxy_progress_profile_id"] = proxy->profile_id;
                        r.resource_annotations["proxy_progress_communicator_id"] = proxy->communicator_id;
                    }
                    report.fabric_timeline.push_back(std::move(r));
                    annotate_device_lineage(network_fragment.fragment_id, e.subject_id);
                    std::vector<std::pair<uint64_t, uint64_t>> pressure_intervals;
                    std::map<std::pair<std::string, size_t>, std::deque<uint64_t>> pending_waits;
                    for (const auto &event : result.execution_events) {
                        const auto key = std::make_pair(event.link_id, event.attempt);
                        if (event.kind == Fabric::FabricEventKind::CreditWait) {
                            pending_waits[key].push_back(event.time_ps);
                        } else if (event.kind == Fabric::FabricEventKind::Dequeue) {
                            auto pending = pending_waits.find(key);
                            if (pending == pending_waits.end() || pending->second.empty())
                                continue;
                            const uint64_t wait_start = pending->second.front();
                            pending->second.pop_front();
                            if (event.time_ps > wait_start)
                                pressure_intervals.emplace_back(wait_start, event.time_ps);
                        }
                    }
                    std::sort(pressure_intervals.begin(), pressure_intervals.end());
                    std::vector<std::pair<uint64_t, uint64_t>> merged_pressure_intervals;
                    for (const auto &interval : pressure_intervals) {
                        if (merged_pressure_intervals.empty() ||
                            interval.first > merged_pressure_intervals.back().second) {
                            merged_pressure_intervals.push_back(interval);
                        } else {
                            merged_pressure_intervals.back().second =
                                std::max(merged_pressure_intervals.back().second, interval.second);
                        }
                    }
                    if (merged_pressure_intervals.empty() &&
                        (result.queue_delay_ps > 0 || result.congestion_delay_ps > 0)) {
                        const uint64_t pressure_end =
                            result.congestion_delay_ps > 0
                                ? std::min(result.finish_time_ps,
                                           result.start_time_ps + result.congestion_delay_ps)
                                : result.start_time_ps;
                        const uint64_t pressure_start =
                            result.queue_delay_ps > 0 ? now : result.start_time_ps;
                        if (pressure_end > pressure_start)
                            merged_pressure_intervals.emplace_back(pressure_start, pressure_end);
                        else if (result.finish_time_ps > now)
                            merged_pressure_intervals.emplace_back(now, result.finish_time_ps);
                    }
                    const auto limit = runtime_plan.pressure_interval_limits.find(domain->domain_id);
                    if (limit == runtime_plan.pressure_interval_limits.end() ||
                        merged_pressure_intervals.size() > limit->second)
                        throw std::runtime_error("DENSE_PRESSURE_INTERVAL_LIMIT_EXCEEDED: " +
                                                 domain->domain_id);
                    // Async pressure is emitted at the actual state transition, never reconstructed into past history.
                    if (!async) for (const auto &interval : merged_pressure_intervals) {
                        next(t, "network_pressure_active", e.subject_id, interval.first,
                             Boundary::CommunicationDemand, Origin::NetworkHardwareResources,
                             e.event_id);
                        next(t, "network_pressure_relief", e.subject_id, interval.second,
                             Boundary::CommunicationDemand, Origin::NetworkHardwareResources,
                             e.event_id);
                    }
                    if (!result.fallback_reason.empty())
                        report.fabric_fallback_reasons.push_back(result.fallback_reason);
                    next(t, in_flight_proxy.count(e.subject_id) ? "network_wire_complete"
                                                              : "network_complete",
                         e.subject_id, result.finish_time_ps,
                         Boundary::CommunicationDemand, Origin::NetworkHardwareResources,
                         e.event_id);
                    if (async) { async_results.erase(e.subject_id); async_ready_events.erase(e.subject_id); }
                    }
                } else if (e.event_kind == "network_pressure_active" ||
                           e.event_kind == "network_pressure_relief") {
                    const auto call = demand_call.at(e.subject_id);
                    const auto &demand = demands.at(e.subject_id);
                    const auto &network_fragment =
                        stages.at(stage_location.at(demand_stage.at(e.subject_id)).first)
                            .at(stage_location.at(demand_stage.at(e.subject_id)).second)
                            .fragment;
                    ResourceFeedback feedback;
                    feedback.kind = ResourceFeedbackKind::NetworkBackpressureChanged;
                    feedback.request_id = network_fragment.request_id.empty()
                                              ? (demand.data_request_id.empty()
                                                     ? calls.at(call).request_ids.front()
                                                     : demand.data_request_id)
                                              : network_fragment.request_id;
                    feedback.fragment_id = network_fragment.fragment_id;
                    feedback.batch_id = network_fragment.batch_id;
                    feedback.iteration_id = network_fragment.iteration_id;
                    feedback.model_execution_call_id = call;
                    feedback.subject_id = e.subject_id;
                    feedback.resource_operation_id = demand.contract.resource_operation_id;
                    feedback.network_demand_id = e.subject_id;
                    feedback.event_time_ps = now;
                    feedback.pressure_active = e.event_kind == "network_pressure_active";
                    const auto &feedback_scopes = demand_runtime_scopes.at(e.subject_id);
                    feedback.feedback_domain =
                        feedback_scopes.size() == 1 ? feedback_scopes.front() : "";
                    feedback.reason = feedback.pressure_active
                                          ? "network_queue_backpressure"
                                          : "network_backpressure_relieved";
                    checked(normalize_resource_feedback(feedback));
                    if (!compact_operation_evidence)
                        report.feedback.push_back(feedback);
                    emit_network_feedback_runtime(feedback, call, e.event_id, t);
                } else if (e.event_kind == "network_complete") {
                    const auto proxy_transfer = in_flight_proxy.find(e.subject_id);
                    if (proxy_transfer != in_flight_proxy.end()) {
                        const auto key = proxy_transfer->second;
                        auto &state = proxy_channels.at(key);
                        if (!state.credits_in_use)
                            throw std::runtime_error("DENSE_NETWORK_PROXY_CREDIT_RETURN_UNDERFLOW");
                        --state.credits_in_use;
                        in_flight_proxy.erase(proxy_transfer);
                        if (!state.waiting.empty()) {
                            auto waiting = std::move(state.waiting.front());
                            state.waiting.pop_front();
                            post_proxy_transfer(t, key, waiting.first, now, waiting.second, e.event_id);
                        }
                    }
                    const auto call = demand_call.at(e.subject_id);
                    const auto step =
                        coordinator.complete_resource_network_demand(e.subject_id, now);
                    append(step);
                    const auto &network_fragment =
                        stages.at(stage_location.at(demand_stage.at(e.subject_id)).first)
                            .at(stage_location.at(demand_stage.at(e.subject_id)).second)
                            .fragment;
                    annotate_device_lineage(network_fragment.fragment_id, e.subject_id);
                    demand_runtime_scopes.erase(e.subject_id);
                    demand_runtime_request_ids.erase(e.subject_id);
                    const auto &stage = demand_stage.at(e.subject_id);
                    --pending[stage];
                    schedule_demands(step, call, stage, now, e.event_id, t);
                    if (pending[stage] == 0)
                        next(t, "stage_complete", stage, now, Boundary::ExecutionFragment,
                             Origin::ExecutionSemantics, e.event_id);
                } else if (e.event_kind == "stage_complete") {
                    const auto &id = e.subject_id;
                    if (!completed_stages.insert(id).second)
                        throw std::runtime_error("DENSE_STAGE_COMPLETED_TWICE");
                    if (buffers.complete_consumer(id)) {
                        for (auto waiting = buffer_waiters.begin();
                             waiting != buffer_waiters.end();) {
                            const auto &[owner, index] = stage_location.at(waiting->stage);
                            if (buffers.acquire(waiting->stage,
                                                stages.at(owner).at(index).buffer_outputs)) {
                                grant_buffer(*waiting, now, e.event_id, t);
                                waiting = buffer_waiters.erase(waiting);
                            } else
                                ++waiting;
                        }
                    }
                    const auto location = stage_location.at(id);
                    auto &plan = stages.at(location.first);
                    const auto router = plan.at(location.second).fragment;
                    if (p.moe_des.enabled &&
                        router.operation_kind.find("::moe_router") != std::string::npos) {
                        const auto &active_call = calls.at(location.first);
                        auto expanded = [&] {
                            if (!p.parallel_plan.enabled())
                                return build_moe_expert_des(p, active_call, sources, router);
                            const auto &local = parallel_stage(
                                p, sources.at(active_call.request_ids.front()), router.operation_kind);
                            const auto expert_profile = parallel_moe_profile(p, local);
                            std::map<std::string, S1RuntimeRequest> members;
                            for (const auto &member : active_call.request_ids) {
                                const auto &source = sources.at(member);
                                auto &copy = members[member];
                                copy.request_id = source.request_id;
                                copy.prompt_tokens = source.prompt_tokens;
                                copy.decode_tokens = source.decode_tokens;
                                copy.participants = parallel_pd && !active_call.is_prefill(member)
                                    ? local.decode_tp_devices : local.tp_devices;
                            }
                            return build_moe_expert_des(expert_profile, active_call, members, router);
                        }();
                        if (stage_successors[id].size() != 1)
                            throw std::runtime_error("MOE_COMBINE_DEPENDENCY_INVALID");
                        const auto combine = stage_successors[id].front();
                        stage_successors[id].clear();
                        std::set<std::string> terminals;
                        for (const auto &intent : expanded)
                            terminals.insert(intent.fragment.fragment_id);
                        for (const auto &intent : expanded)
                            for (const auto &dep : intent.fragment.dependency_fragment_ids)
                                terminals.erase(dep);
                        if (terminals.empty())
                            throw std::runtime_error("MOE_NO_TERMINAL_EXPERT");
                        auto &combine_fragment =
                            plan.at(stage_location.at(combine).second).fragment;
                        combine_fragment.dependency_fragment_ids.assign(terminals.begin(),
                                                                        terminals.end());
                        stage_dependencies[combine] = terminals.size();
                        for (const auto &terminal : terminals)
                            stage_successors[terminal].push_back(combine);
                        checked(coordinator.extend_resource_call(location.first, expanded.size()));
                        remaining_stages[location.first] += expanded.size();
                        const auto count = plan.size() + expanded.size();
                        for (auto &intent : plan)
                            intent.expected_fragment_count_for_call = count;
                        for (auto &intent : expanded) {
                            if (intent.device_task)
                                runtime_plan.select_scoped_device_profile(*intent.device_task, calls.at(location.first));
                            intent.expected_fragment_count_for_call = count;
                            const auto &fragment = intent.fragment;
                            if (!stage_location
                                     .emplace(fragment.fragment_id,
                                              std::make_pair(location.first, plan.size()))
                                     .second)
                                throw std::runtime_error("MOE_FRAGMENT_DUPLICATED");
                            stage_dependencies[fragment.fragment_id] =
                                fragment.dependency_fragment_ids.size();
                            for (const auto &dep : fragment.dependency_fragment_ids) {
                                if (!stage_location.count(dep))
                                    throw std::runtime_error("MOE_DEPENDENCY_MISSING");
                                stage_successors[dep].push_back(fragment.fragment_id);
                            }
                            plan.push_back(std::move(intent));
                        }
                    }
                    for (const auto &successor : stage_successors[id])
                        if (--stage_dependencies.at(successor) == 0)
                            schedule_ready_stage(t, successor, now, e.event_id);
                    const auto &call = stage_location.at(id).first;
                    if (--remaining_stages.at(call) == 0) {
                        uint64_t service = 0;
                        if (!swap_calls.count(call) && !handoff_requests.count(call))
                            service = phase_service(calls.at(call).phase);
                        if (const auto *work = phase_host_work(calls.at(call).phase)) {
                            service = total_return(calls.at(call), *work);
                            shared_stalls.erase(call);
                        }
                        const auto pending = pending_runner.find(call);
                        if (pending != pending_runner.end()) {
                            auto &issue = runtime_events.events.at(pending->second.event_index);
                            const auto &cost = envelope->phases.at(issue.model_phase);
                            const auto members = issue.batch_request_ids.size();
                            if (!members || issue.model_execution_call_id != call)
                                throw std::runtime_error("RUNNER_ENVELOPE_INVALID_CALL");
                            const auto duration = now - pending->second.dispatch_start;
                            const auto layer_ps = host_work_sum(0, cost.runner_ps, p.layers) /
                                                  envelope->reference_layers;
                            const auto runner = host_work_sum(layer_ps, cost.additional_member_ps, members - 1);
                            const auto ready = host_work_sum(cost.dispatch_ps, runner, 1);
                            const auto bound = host_work_sum(ready, cost.return_ps, 1);
                            // Dispatch and return are within the prior joint residual.
                            // Respect both boundaries even if the residual was zero.
                            const auto tail = std::max(cost.return_ps,
                                service > cost.dispatch_ps ? service - cost.dispatch_ps : uint64_t{0});
                            const auto wait = std::max(tail, bound > duration ? bound - duration : uint64_t{0});
                            const auto extra = host_work_sum(wait, cost.dispatch_ps, 1) - service;
                            issue.detail += ";runner_bound_ps=" + std::to_string(runner) +
                                ";runner_device_path_ps=" + std::to_string(duration - cost.dispatch_ps) +
                                ";runner_return_ps=" + std::to_string(cost.return_ps) +
                                ";runner_extra_ps=" + std::to_string(extra) +
                                ";runner_tail_ps=" + std::to_string(wait) +
                                ";runner_extrapolated=" + std::to_string(
                                    p.layers != envelope->reference_layers || members > envelope->max_members);
                            service = wait;
                            pending_runner.erase(pending);
                        }
                        if (service) {
                            if (now > std::numeric_limits<uint64_t>::max() - service)
                                throw std::runtime_error("DENSE_RUNTIME_SERVICE_OVERFLOW");
                            next(t, "runtime_service_complete", call, now + service,
                                 Boundary::ModelExecutionCall, Origin::InferenceRuntime,
                                 e.event_id);
                        } else
                            next(t,
                                 swap_calls.count(call)
                                     ? "swap_complete"
                                     : (handoff_requests.count(call) ? "handoff_complete"
                                                                     : "call_complete"),
                                 call, now, Boundary::ModelExecutionCall,
                                 Origin::ExecutionSemantics, e.event_id);
                    }
                } else if (e.event_kind == "runtime_service_complete") {
                    const auto &call = e.subject_id;
                    next(t,
                         swap_calls.count(call)
                             ? "swap_complete"
                             : (handoff_requests.count(call) ? "handoff_complete"
                                                             : "call_complete"),
                         call, now, Boundary::ModelExecutionCall, Origin::InferenceRuntime,
                         e.event_id);
                } else if (e.event_kind == "swap_complete") {
                    const auto [id, out] = swap_calls.at(e.subject_id);
                    emit_runtime(RuntimeEventKind::KVSwapReady, id, e.subject_id, now);
                    runtime_events.events.back().detail +=
                        out ? ";action=swap_out_ready" : ";action=swap_in_ready";
                    if (out) {
                        if (!swap_out_pending)
                            throw std::runtime_error("RUNTIME_SWAP_BATCH_INVALID");
                        if (--swap_out_pending == 0) {
                            // Keep all logical reservations until the complete victim set is
                            // resident off device.
                            for (const auto &victim : swap_out_batch) {
                                Runtime::RuntimeTrigger done{
                                    Runtime::RuntimeTriggerKind::KvOffloadCompleted,
                                    now,
                                    {},
                                    "",
                                    false,
                                    {victim}};
                                done.defer_dispatch = true;
                                // Keep the victim-batch release atomic for admission as well.
                                done.defer_admission = true;
                                issue(advance_runtime(done), now, e.event_id, t);
                            }
                            swap_out_batch.clear();
                            issue(advance_runtime({Runtime::RuntimeTriggerKind::SchedulerTick,
                                                   now,
                                                   {},
                                                   "",
                                                   false}),
                                  now, e.event_id, t);
                        }
                    } else {
                        issue(advance_runtime({Runtime::RuntimeTriggerKind::KvRestoreCompleted,
                                               now,
                                               {},
                                               "",
                                               false,
                                               {id}}),
                              now, e.event_id, t);
                    }
                } else if (e.event_kind == "handoff_complete") {
                    const auto &id = handoff_requests.at(e.subject_id);
                    if(parallel_pd) {
                        for(const auto& [ref,stride]:parallel_refs(sources.at(id),true)) {
                            (void)stride;Memory::KVCacheOperation op;op.schema_version="tilesim.kv-cache.operation.v2";
                            op.operation_id="pd_publish::"+id+"::"+ref.pool_id;op.request_id=id;
                            op.fragment_id=op.model_execution_call_id=op.operation_id;op.kind=Memory::KVOperationKind::Publish;
                            op.source_pool=ref.pool_id;op.source=ref;op.event_time_ps=now;apply_control(op,e.event_id);
                        }
                        for(const auto& [ref,stride]:parallel_refs(sources.at(id),false)) {
                            (void)stride;Memory::KVCacheOperation op;op.schema_version="tilesim.kv-cache.operation.v2";
                            op.operation_id="pd_source_release::"+id+"::"+ref.pool_id;op.request_id=id;
                            op.fragment_id=op.model_execution_call_id=op.operation_id;op.kind=Memory::KVOperationKind::Release;
                            op.source_pool=ref.pool_id;op.source=ref;op.event_time_ps=now;apply_control(op,e.event_id);
                        }
                    }
                    if (multirank_pd || parallel_pd) handoff_done_requests.insert(id);
                    emit_runtime(RuntimeEventKind::KVHandoffReady, id, "", now);
                    issue(advance_runtime({Runtime::RuntimeTriggerKind::KvHandoffCompleted,
                                           now,
                                           {},
                                           "cache_intent_" + id + "_handoff",
                                           false,
                                           {id}}),
                          now, e.event_id, t);
                } else if (e.event_kind == "call_complete") {
                    const auto &call = calls.at(e.subject_id);
                    std::vector<Runtime::RuntimeRequestInput> prefix_arrivals;
                    for (const auto &id : call.request_ids) {
                        Memory::KVCacheOperation publish;
                        publish.operation_id = "publish::" + call.call_id + "::" + id;
                        publish.request_id = id;
                        publish.fragment_id = publish.operation_id;
                        publish.model_execution_call_id = call.call_id;
                        publish.kind = Memory::KVOperationKind::Publish;
                        publish.event_time_ps = now;
                        if(p.parallel_plan.enabled()) {
                            for(const auto& [ref,stride]:parallel_refs(sources.at(id),parallel_pd&&call.phase!=Runtime::ModelCallPhase::Prefill)) {
                                (void)stride;auto local=publish;local.schema_version="tilesim.kv-cache.operation.v2";
                                local.operation_id+="::"+ref.pool_id;local.fragment_id=local.operation_id;
                                local.source_pool=ref.pool_id;local.source=ref;apply_control(local,e.event_id);
                            }
                        } else if (multirank_pd) {
                            const auto &owners = call.phase == Runtime::ModelCallPhase::Prefill
                                                     ? participants : p.pd_decode_devices;
                            for (size_t rank = 0; rank < owners.size(); ++rank) {
                                auto local = publish;
                                local.operation_id += "/rank" + std::to_string(rank);
                                local.fragment_id = local.operation_id;
                                local.schema_version = "tilesim.kv-cache.operation.v2";
                                local.source_pool = owners[rank];
                                local.source = kv_placement(owners[rank]);
                                apply_control(local, e.event_id);
                            }
                        } else apply_control(publish, e.event_id);
                        if (!call.recompute && call.is_prefill(id) &&
                            call.token_end.at(id) == sources.at(id).prompt_tokens) {
                            prefix_sources_ready.insert(id);
                            if (sources.at(id).automatic_prefix_cache)
                                prefix_index.publish(id, sources.at(id).prompt_token_ids);
                            auto &waiting = prefix_waiting[id];
                            prefix_arrivals.insert(prefix_arrivals.end(), waiting.begin(),
                                                   waiting.end());
                            waiting.clear();
                        }
                    }
                    const auto emits_token = [&](const auto &id) {
                        return !call.recompute && (call.is_decode(id) ||
                            (call.is_prefill(id) && call.token_end.at(id) == sources.at(id).prompt_tokens));
                    };
                    // Only actual outputs use the response worker. A partial Prefill
                    // does not enter the batch barrier or reserve stream service.
                    uint64_t response_wait = 0, response_service = 0, released = now;
                    uint64_t outputs = 0, first_outputs = 0;
                    if (boundary_cost.prepare_workers) {
                        for (const auto &id : call.request_ids) {
                            if (!emits_token(id))
                                continue;
                            ++outputs;
                            first_outputs += !last_token_delivery.count(id);
                        }
                        if (outputs) {
                            response_wait = std::max(now, response_free_ps) - now;
                            // The intercept covers one output. First-token processing
                            // additionally blocks release until the group is drained.
                            response_service = host_work_sum(0, boundary_cost.delivery_per_other_request_ps, outputs - 1);
                            if (first_outputs)
                                response_service = host_work_sum(response_service, boundary_cost.response_member_ps,
                                                                 first_outputs - 1);
                            released = response_free_ps = host_work_sum(now + response_wait, response_service, 1);
                        }
                    }
                    for (const auto &id : call.request_ids) {
                        if (!emits_token(id))
                            continue;
                        if (!boundary_cost.enabled()) {
                            emit_runtime(RuntimeEventKind::DecodeStep, id, call.call_id, now);
                            continue;
                        }
                        if (!client_active_requests)
                            throw std::runtime_error("REQUEST_BOUNDARY_OUTPUT_WITHOUT_ARRIVAL");
                        const auto previous = last_token_delivery.find(id);
                        const auto delivery_ps = boundary_cost.prepare_workers ? boundary_cost.delivery_base_ps :
                            host_work_sum(boundary_cost.delivery_base_ps,
                                          boundary_cost.delivery_per_other_request_ps, client_active_requests - 1);
                        const auto write_start = std::max(released, writer_free_ps);
                        const auto write_service = host_work_sum(boundary_cost.write_ps,
                            boundary_cost.first_write_ps, previous == last_token_delivery.end() ? 1 : 0);
                        writer_free_ps = host_work_sum(write_start, write_service, 1);
                        uint64_t ready_ps = host_work_sum(writer_free_ps, delivery_ps, 1);
                        if (previous == last_token_delivery.end())
                            ready_ps = host_work_sum(ready_ps, boundary_cost.first_token_delivery_ps, 1);
                        else
                            ready_ps = std::max(ready_ps, previous->second.time_ps);
                        next(t, "client_token", id, ready_ps, Boundary::Request,
                             Origin::InferenceRuntime, e.event_id);
                        auto &record = t.emitted_events.back().event;
                        if (previous != last_token_delivery.end())
                            record.dependency_event_ids.push_back(previous->second.event_id);
                        delivery_calls.emplace(record.event_id, DeliveryOrigin{
                            call.call_id, now, delivery_ps,
                            previous == last_token_delivery.end() ? boundary_cost.first_token_delivery_ps : 0,
                            response_wait, response_service, write_start - released, write_service});
                        last_token_delivery[id] = {ready_ps, record.event_id};
                    }
                    if (call.recompute) {
                        issue(advance_runtime({Runtime::RuntimeTriggerKind::ModelExecutionCompleted,
                                               now,
                                               {},
                                               call.call_id,
                                               false}),
                              now, e.event_id, t);
                    } else {
                        Runtime::RuntimeTrigger completion{
                            Runtime::RuntimeTriggerKind::ModelExecutionCompleted,
                            now,
                            {},
                            call.call_id,
                            false};
                        completion.defer_dispatch = automatic_prefix || runtime_plan.automatic_pressure ||
                                                    !trace.runtime_interruptions.empty();
                        issue(advance_runtime(completion), now, e.event_id, t);
                        for (const auto &state : machine.snapshot()) {
                            for (const auto &item : trace.runtime_interruptions) {
                                if (state.request_id != item.request_id ||
                                    state.processed_decode_tokens != item.after_output_tokens ||
                                    !applied_interruptions
                                         .emplace(item.request_id, item.after_output_tokens)
                                         .second)
                                    continue;
                                std::vector<std::string> affected{item.request_id};
                                if (item.rank_failover) {
                                    affected = call.request_ids;
                                    const auto states = machine.snapshot();
                                    if (affected.size() != sources.size() || states.size() != sources.size() ||
                                        std::any_of(states.begin(), states.end(), [&](const auto &member) {
                                            return !member.outstanding_call_id.empty() ||
                                                   member.processed_decode_tokens != item.after_output_tokens ||
                                                   !allocated.count(member.request_id);
                                        }))
                                        throw std::runtime_error("RANK_FAILOVER_JOINT_BOUNDARY_REQUIRED");
                                }
                                Runtime::RuntimeTrigger preempt{
                                    Runtime::RuntimeTriggerKind::Preempt,
                                    now,
                                    {},
                                    "",
                                    false,
                                    affected};
                                preempt.discard_kv = item.cache_policy == "recompute";
                                preempt.defer_dispatch = true;
                                issue(advance_runtime(preempt), now, e.event_id, t);
                                for (const auto &id : affected) {
                                    if (item.cache_policy != "recompute") continue;
                                    Memory::KVCacheOperation release;
                                    release.operation_id = "preempt_release::" + call.call_id + "::" + id;
                                    release.fragment_id = release.operation_id;
                                    release.request_id = id;
                                    release.model_execution_call_id = call.call_id;
                                    release.kind = Memory::KVOperationKind::Release;
                                    release.event_time_ps = now;
                                    apply_control(release, e.event_id);
                                    allocated.erase(id);
                                }
                                pending_recovery[item.request_id] = item;
                                if (item.rank_failover) {
                                    const auto &f = *item.rank_failover;
                                    if (f.timeout_ps > std::numeric_limits<uint64_t>::max() - now)
                                        throw std::runtime_error("RANK_FAILOVER_TIME_OVERFLOW");
                                    rank_loss_time = now;
                                    next(t, f.detection_ps >= f.timeout_ps ? "rank_takeover_timeout"
                                                                         : "rank_loss_detected",
                                         item.request_id, now + std::min(f.timeout_ps, f.detection_ps),
                                         Boundary::ModelExecutionCall, Origin::ExecutionSemantics, e.event_id);
                                    continue;
                                }
                                if (item.resume_delay_ps >
                                    std::numeric_limits<uint64_t>::max() - now)
                                    throw std::runtime_error("RUNTIME_RESUME_TIME_OVERFLOW");
                                next(t, "runtime_resume", item.request_id,
                                     now + item.resume_delay_ps, Boundary::ModelExecutionCall,
                                     Origin::ExecutionSemantics, e.event_id);
                            }
                        }
                        const bool output_boundary =
                            std::any_of(call.request_ids.begin(), call.request_ids.end(),
                                        [&](const auto &id) {
                                            return call.is_decode(id) ||
                                                   (call.is_prefill(id) && call.token_end.at(id) ==
                                                    sources.at(id).prompt_tokens);
                                        });
                        if (runtime_plan.automatic_pressure && output_boundary && !swap_out_pending) {
                            auto victims = machine.pressure_victims(now);
                            if (swap_pressure && !victims.empty()) {
                                uint64_t available = trace.policy.swap_capacity_bytes -
                                                     coordinator.kv_cache_.resident_bytes(
                                                         trace.policy.swap_endpoint) -
                                                     coordinator.kv_cache_.reserved_bytes(
                                                         trace.policy.swap_endpoint);
                                for (const auto &id : victims) {
                                    if (allocated.at(id) > available) {
                                        victims.clear();
                                        break;
                                    }
                                    available -= allocated.at(id);
                                }
                                swap_out_batch = victims;
                                swap_out_pending = victims.size();
                            }
                            for (const auto &id : victims) {
                                Runtime::RuntimeTrigger preempt{
                                    Runtime::RuntimeTriggerKind::Preempt, now, {}, "", false, {id}};
                                preempt.discard_kv = !swap_pressure;
                                preempt.defer_dispatch = true;
                                issue(advance_runtime(preempt), now, e.event_id, t);
                                if (swap_pressure) {
                                    emit_runtime(RuntimeEventKind::MemoryBackpressure, id,
                                                 call.call_id, now);
                                    runtime_events.events.back().detail +=
                                        ";pressure_policy=" + trace.policy.pressure_policy +
                                        ";action=swap_out";
                                    begin_swap(id, true, now, e.event_id, t);
                                    continue;
                                }
                                Memory::KVCacheOperation release;
                                release.operation_id =
                                    "pressure_release::" + call.call_id + "::" + id;
                                release.fragment_id = release.operation_id;
                                release.request_id = id;
                                release.model_execution_call_id = call.call_id;
                                release.kind = Memory::KVOperationKind::Release;
                                release.event_time_ps = now;
                                apply_control(release, e.event_id);
                                allocated.erase(id);
                                emit_runtime(RuntimeEventKind::MemoryBackpressure, id, call.call_id,
                                             now);
                                runtime_events.events.back().detail +=
                                    ";pressure_policy=" + trace.policy.pressure_policy +
                                    ";action=discard_for_recompute";
                                Runtime::RuntimeTrigger recover{
                                    Runtime::RuntimeTriggerKind::Recover, now, {}, "", false, {id}};
                                recover.defer_dispatch = true;
                                issue(advance_runtime(recover), now, e.event_id, t);
                            }
                        }
                        if (completion.defer_dispatch)
                            issue(advance_runtime({Runtime::RuntimeTriggerKind::SchedulerTick,
                                                   now,
                                                   {},
                                                   "",
                                                   false}),
                                  now, e.event_id, t);
                    }
                    for (const auto &arrival : prefix_arrivals) {
                        prefix_ready_inputs.emplace(arrival.request_id, arrival);
                        next(t, "prefix_ready", arrival.request_id, now,
                             Boundary::ModelExecutionCall, Origin::ExecutionSemantics, e.event_id);
                    }
                    if (retire_completed_calls) {
                        const auto &call_id = e.subject_id;
                        if (remaining_stages.at(call_id) != 0)
                            throw std::runtime_error("DENSE_RETIRE_CALL_INCOMPLETE: " + call_id);
                        const auto &plan = stages.at(call_id);
                        for (const auto &intent : plan) {
                            const auto &id = intent.fragment.fragment_id;
                            if (!completed_stages.count(id) || stage_dependencies.at(id) ||
                                pending.at(id) || !intent.buffer_outputs.empty())
                                throw std::runtime_error("DENSE_RETIRE_STAGE_INCOMPLETE: " + id);
                        }
                        coordinator.retire_completed_resource_call(call_id, now);
                        for (const auto &intent : plan) {
                            const auto &id = intent.fragment.fragment_id;
                            completed_stages.erase(id);
                            stage_dependencies.erase(id);
                            pending.erase(id);
                            stage_successors.erase(id);
                            stage_location.erase(id);
                        }
                        retired_fragment_count += plan.size();
                        remaining_stages.erase(call_id);
                        stages.erase(call_id);
                        if (!boundary_cost.enabled())
                            calls.erase(call_id);
                    }
                } else if (e.event_kind == "rank_takeover_timeout") {
                    throw std::runtime_error("RANK_TAKEOVER_TIMEOUT: attempts=" +
                                             std::to_string(takeover_attempts));
                } else if (e.event_kind == "rank_loss_detected" ||
                           e.event_kind == "rank_takeover_attempt") {
                    const auto &item = pending_recovery.at(e.subject_id);
                    const auto &f = item.rank_failover.value();
                    const auto elapsed = now - rank_loss_time;
                    const bool retry = e.event_kind == "rank_takeover_attempt";
                    if (retry) ++takeover_attempts;
                    if (retry && elapsed >= f.ready_after_ps) {
                        next(t, "runtime_resume", item.request_id, now, Boundary::ModelExecutionCall,
                             Origin::ExecutionSemantics, e.event_id);
                    } else {
                        if (takeover_attempts >= f.max_attempts)
                            throw std::runtime_error("RANK_TAKEOVER_ATTEMPTS_EXHAUSTED");
                        const auto cost = item.resume_delay_ps + (retry ? f.retry_backoff_ps : 0);
                        const auto remaining = f.timeout_ps - elapsed;
                        next(t, cost > remaining ? "rank_takeover_timeout" : "rank_takeover_attempt",
                             item.request_id, now + std::min(cost, remaining),
                             Boundary::ModelExecutionCall, Origin::ExecutionSemantics, e.event_id);
                    }
                } else if (e.event_kind == "runtime_resume") {
                    const auto item = pending_recovery.at(e.subject_id);
                    std::vector<std::string> affected{item.request_id};
                    if (item.rank_failover) {
                        // Attempts never allocate or publish KV. Commit the logical rank
                        // once, then let normal recompute schedule new device/TX work.
                        const auto &f = *item.rank_failover;
                        auto rank = std::find(participants.begin(), participants.end(), f.failed_device);
                        if (takeover_committed || !takeover_attempts || rank == participants.end() ||
                            !allocated.empty())
                            throw std::runtime_error("RANK_FAILOVER_STALE_OR_DUPLICATE");
                        *rank = f.standby_device;
                        affected.clear();
                        for (const auto &request : trace.requests) {
                            sources.at(request.request_id).participants = participants;
                            affected.push_back(request.request_id);
                        }
                        takeover_committed = true;
                    }
                    pending_recovery.erase(e.subject_id);
                    issue(advance_runtime({Runtime::RuntimeTriggerKind::Recover,
                                           now,
                                           {},
                                           "",
                                           false,
                                           affected}),
                          now, e.event_id, t);
                } else if (e.event_kind == "prefix_ready") {
                    issue(advance_runtime({Runtime::RuntimeTriggerKind::RequestArrival,
                                           now,
                                           {prefix_ready_inputs.at(e.subject_id)},
                                           "",
                                           false}),
                          now, e.event_id, t);
                } else
                    throw std::runtime_error("DENSE_EVENT_UNKNOWN");
                // KV pool transitions are committed on the same DES event, then
                // delivered to the runtime before the next event is selected.
                // Each pool has an independent pressure source and relief.
                size_t pressure_cursor = 0;
                while (pressure_cursor < pending_kv_pressure_triggers.size()) {
                    auto pressure = pending_kv_pressure_triggers[pressure_cursor++];
                    if (pressure.pressure_active)
                        active_kv_pressure_domains.insert(pressure.feedback_domain);
                    else
                        active_kv_pressure_domains.erase(pressure.feedback_domain);
                    pressure.target_request_ids.clear();
                    issue(advance_runtime(pressure), now, e.event_id, t);
                }
                pending_kv_pressure_triggers.clear();
                if (active_kv_pressure_domains.empty()) {
                    for (const auto &id : kv_pressure_blocked_requests) {
                        emit_runtime(RuntimeEventKind::MemoryBackpressure, id, "", now);
                        runtime_events.events.back().detail += ";action=kv_pool_pressure_relief";
                    }
                    kv_pressure_blocked_requests.clear();
                } else {
                    for (const auto &state : machine.snapshot())
                        if (state.lifecycle == Runtime::RuntimeRequestLifecycle::Queued &&
                            kv_pressure_blocked_requests.insert(state.request_id).second) {
                            emit_runtime(RuntimeEventKind::MemoryBackpressure,
                                         state.request_id, "", now);
                            runtime_events.events.back().detail +=
                                ";action=kv_pool_pressure_admission_wait";
                        }
                }
                if (!window_domain.empty()) {
                    if (host_times.empty() || host_times.begin()->first != now)
                        throw std::runtime_error("UE_SIM_HOST_FRONTIER_MISMATCH");
                    if (--host_times.begin()->second == 0)
                        host_times.erase(host_times.begin());
                    for (const auto &record : t.emitted_events)
                        ++host_times[record.event.event_time_ps];
                    const auto bound = host_times.empty() ? UINT64_MAX : host_times.begin()->first;
                    if (window_module && bound > now) {
                        if (const auto w = window_module->close_timestamp(now, bound)) {
                            // The scalar kernel compares decimal event IDs lexically.
                            // Preserve its ordinals across digit boundaries (e.g. 999/1000).
                            event_sequence += w->silent_ticks;
                            const auto id = "ipdc-window::" + std::to_string(w->epoch);
                            t.emitted_events.push_back(event(id, window_domain, "fabric_service",
                                w->wake_ps, Boundary::CommunicationDemand,
                                Origin::NetworkHardwareResources, e.event_id));
                            fabric_wakes.emplace(id, FabricWake{window_domain, w->epoch});
                            ++host_times[w->wake_ps];
                        }
                    }
                }
            } catch (const std::exception &error) {
                t.result =
                    contract_fail_closed(ErrorCategory::ContractViolation, "DENSE_EXECUTION_FAILED",
                                         error.what(), e.subject_id);
                transition_failure = t.result;
                t.failure_kind = DesFailureKind::ModelStall;
            }
            return t;
        };
    // Only the timing-only path may discard committed payloads. Detailed
    // attribution, replay, native feedback and snapshots keep the full journal.
    const bool stream_commits = retire_completed_calls && !runtime_plan.needs_native_history &&
        !request.enable_request_attribution && !request.enable_tail_attribution &&
        !request.enable_execution_replay && !restored_snapshot;
    DenseRuntime::CommitIndex commits;
    const auto index_commit = [&](const SimulationEventIngressRecord &record) {
        commits.record_commit(record, output, stream_commits);
    };
    auto solved = restored_snapshot
        ? DeterministicDesKernel().resume(run, restored_snapshot->checkpoint, handler)
        : stream_commits ? run_des_stream(run, initial, handler, index_commit)
                         : DeterministicDesKernel().run(run, initial, handler);
    checked(transition_failure);
    checked(solved.result);
    output.dense_processed_new_events = processed_new_events;
    if (joint_checkpoint) {
        std::ostringstream evidence;
        evidence << "{\"resource_state\":" << coordinator.resource_boundary_state_json()
                 << ",\"runtime\":" << machine.boundary_state_json()
                 << ",\"model_calls\":" << calls.size()
                 << ",\"stages\":" << stage_location.size()
                 << ",\"completed_stages\":" << completed_stages.size()
                 << ",\"network_demands\":" << demands.size()
                 << ",\"pending_events\":" << solved.checkpoint.pending_events.size()
                 << ",\"pd_completed_handoffs\":" << handoff_done_requests.size()
                 << ",\"pd_active_pressure_domains\":" << active_kv_pressure_domains.size()
                 << ",\"pd_blocked_requests\":" << kv_pressure_blocked_requests.size()
                 << ",\"event_sequence\":" << event_sequence << ",\"fabric\":{";
        bool first = true;
        for (const auto &[id, module] : modules) {
            const auto *flow = dynamic_cast<const Fabric::FlowDesFabricModule *>(module.get());
            if (!flow || flow->async_enabled())
                throw std::runtime_error("DENSE_JOINT_FABRIC_STATE_UNSUPPORTED");
            if (!first) evidence << ',';
            first = false;
            evidence << '\"' << escape_json_string(id) << "\":" << flow->reservation_boundary_state_json();
        }
        evidence << "},\"source_selections\":{";
        first=true;for(const auto& selection:p.tilelang_kernels){
            uint64_t submitted=0,completed=0;
            for(const auto& op:report.operations){const auto hit=op.attributes.find("source_selection_id");
                if(hit!=op.attributes.end() && hit->second==selection.id){++submitted;completed+=completed_stages.count(op.contract.fragment_id);}}
            if(!first)evidence<<',';
            first=false;evidence<<'"'<<escape_json_string(selection.id)<<"\":{\"program_sha256\":\""<<Core::sha256_content(selection.program)
                <<"\",\"submitted\":"<<submitted<<",\"completed\":"<<completed;
            if(!selection.rank_programs.empty()) {
                evidence<<",\"rank_program_sha256\":{";bool comma=false;
                for(const auto &[rank,encoded]:selection.rank_programs) {
                    if(comma)evidence<<',';
                    comma=true;
                    evidence<<'"'<<escape_json_string(rank)<<"\":\""<<Core::sha256_content(encoded)<<'"';
                }
                evidence<<'}';
            }
            evidence<<'}';
        }
        evidence << "},\"buffer_leases\":[";
        first=true;for(const auto& lease:buffers.live_leases()){
            if(!first)evidence<<',';
            first=false;
            evidence<<"{\"producer\":\""<<escape_json_string(lease.producer)<<"\",\"pool\":\""<<escape_json_string(lease.pool)<<"\",\"bytes\":"<<lease.bytes<<",\"consumers\":[";
            bool comma=false;for(const auto& consumer:lease.consumers){if(comma)evidence<<',';comma=true;evidence<<'"'<<escape_json_string(consumer)<<'"';}evidence<<"]}";
        }
        evidence << "],\"pending_event_records\":[";
        first = true;
        for (const auto &record : solved.checkpoint.pending_events) {
            if (!first) evidence << ',';
            first = false;
            const auto &e = record.event;
            evidence << "{\"id\":\"" << escape_json_string(e.event_id)
                     << "\",\"kind\":\"" << escape_json_string(e.event_kind)
                     << "\",\"subject\":\"" << escape_json_string(e.subject_id)
                     << "\",\"time_ps\":" << e.event_time_ps << ",\"dependencies\":[";
            bool first_dependency = true;
            for (const auto &id : e.dependency_event_ids) {
                if (!first_dependency) evidence << ',';
                first_dependency = false;
                evidence << '\"' << escape_json_string(id) << '\"';
            }
            evidence << "]}";
        }
        evidence << "],\"subject_versions\":{";
        first = true;
        for (const auto &[id, version] : solved.checkpoint.subject_versions) {
            if (!first) evidence << ',';
            first = false;
            evidence << '\"' << escape_json_string(id) << "\":" << version;
        }
        evidence << "}}";
        output.dense_state_evidence_json = evidence.str();
        if (solved.termination == DesTermination::BoundaryReached || solved.completed()) {
            std::map<std::string, std::shared_ptr<const Fabric::FlowDesFabricModule>> frozen_fabric;
            for (const auto &[id, module] : modules) {
                const auto *flow = dynamic_cast<const Fabric::FlowDesFabricModule *>(module.get());
                frozen_fabric.emplace(id, flow->clone_boundary_state());
            }
            auto owners=capture_owners();
            DenseRuntime::validate_owners(owners, solved.checkpoint, runtime_plan, buffer_capacities);
            // Encode lazily from frozen real owners. In-process checkpoints do not
            // acquire persistence size limits or duplicate a binary archive eagerly.
            const auto encoder = DenseRuntime::snapshot_encoder(p.parallel_plan.enabled());
            output.dense_snapshot = std::make_shared<const DenseRuntimeSnapshot>(
                std::move(owners), solved.checkpoint, joint_sha, std::move(frozen_fabric),encoder);
            if(solved.termination == DesTermination::BoundaryReached){
            report.result = contract_success();
            report.invariant_report = coordinator.check_resource_invariants();
            checked(report.invariant_report.result);
            report.des_termination = to_string(solved.termination);
            report.des_committed_events = solved.committed_events;
            report.des_committed_event_count = solved.committed_events.size();
            report.des_committed_event_digest = solved.committed_event_digest;
            report.completion_time_ps = solved.logical_time_ps;
            output.has_resource_semantic_report = true;
            return output;
            }
        }
    }
    if (runtime_plan.partial_boundary && solved.termination == DesTermination::BoundaryReached) {
        if (!report.operations.empty() || !report.network_demands.empty())
            throw std::runtime_error("DENSE_BOUNDARY_RESOURCE_SIDE_EFFECT");
        report.result = contract_success();
        report.invariant_report = coordinator.check_resource_invariants();
        checked(report.invariant_report.result);
        report.scheduling_path = "dense_runtime_boundary_prefix_v1";
        report.des_termination = to_string(solved.termination);
        report.des_committed_events = solved.committed_events;
        report.des_committed_event_count = solved.committed_events.size();
        report.des_committed_event_digest = solved.committed_event_digest;
        report.completion_time_ps = solved.logical_time_ps;
        execution.has_runtime_event_trace = true;
        execution.runtime_event_summary = summarize(runtime_events);
        execution.runtime_request_summaries = summarize_by_request(runtime_events);
        execution.range_fidelity_resolution = resolve_range_fidelity(input.range, input.requested_fidelity_tier);
        execution.has_range_fidelity_resolution = true;
        execution.fabric_report.scenario_name = trace.trace_name;
        output.has_resource_semantic_report = true;
        output.event_log.push_back("Dense prefix stopped before device/KV/network submission; not a restorable full Dense checkpoint");
        return output;
    }
    if (!solved.completed())
        throw std::runtime_error("DENSE_DES_INCOMPLETE");
    if (!prepared.empty() || !engine_arrivals.empty() || !delivery_calls.empty() ||
        !last_token_delivery.empty() || client_active_requests)
        throw std::runtime_error("REQUEST_BOUNDARY_EXECUTION_INCOMPLETE");
    if (!buffer_waiters.empty())
        throw std::runtime_error("EXECUTION_BUFFER_DEADLOCK");
    const auto source_shape_usage=validate_tilelang_selection_consumption(p,report.operations);
    if(!source_shape_usage.empty()) {
        const auto operation=std::find_if(report.operations.begin(),report.operations.end(),[](const auto &op){
            return op.attributes.count("source_selection_id")!=0;
        });
        if(operation!=report.operations.end())operation->attributes["source_shape_dispatch_summary"]=source_shape_usage;
    }
    if (!buffers.empty())
        throw std::runtime_error("EXECUTION_BUFFER_LEASE_UNRELEASED");
    if (applied_interruptions.size() != trace.runtime_interruptions.size() ||
        !pending_recovery.empty())
        throw std::runtime_error("RUNTIME_INTERRUPTION_UNCONSUMED");
    if (!in_flight_proxy.empty() ||
        std::any_of(proxy_channels.begin(), proxy_channels.end(), [](const auto &entry) {
            return entry.second.credits_in_use || !entry.second.waiting.empty();
        }))
        throw std::runtime_error("DENSE_NETWORK_PROXY_STATE_NOT_DRAINED");
    if (partition_program && consumed_partition_windows.size() != partition_program->windows.size())
        throw std::runtime_error("PARTITION_PROGRAM_UNCONSUMED_WINDOWS");
    if (device_commands && consumed_command_rules.size() != device_commands->rules.size())
        throw std::runtime_error("DEVICE_COMMAND_PROGRAM_UNCONSUMED_RULES");
    if (!machine.replay_complete())
        throw std::runtime_error("RUNTIME_REPLAY_UNCONSUMED_CALLS");
    for (const auto &state : machine.snapshot())
        if (state.lifecycle != Runtime::RuntimeRequestLifecycle::Completed)
            throw std::runtime_error("DENSE_RUNTIME_INCOMPLETE: " + state.request_id);
    report.invariant_report = coordinator.check_resource_invariants();
    checked(report.invariant_report.result);
    // Preserve the live S5 collective state for the canonical execution-replay
    // artifact. Dense runs execute collective intents through the same
    // coordinator as the resource path, but historically only the latter
    // copied `collective_.plans()` into its report. That left dense runs with
    // valid Fabric hop records yet an empty collective_steps array, forcing
    // the UI to claim round/chunk evidence was missing. This is a direct
    // snapshot of the executed state; it does not derive steps from metrics or
    // topology.
    report.collective_plans = coordinator.collective_.plans();
    report.result = contract_success();
    report.scheduling_path = trace.runtime_replay.enabled()
                                 ? "recorded_batch_structure_global_des_v1"
                                 : "dense_runtime_global_des_v1";
    report.completion_time_ps = solved.logical_time_ps;
    report.des_termination = to_string(solved.termination);
    report.des_committed_event_count = stream_commits ? commits.commit_count : solved.committed_events.size();
    report.des_committed_events = std::move(solved.committed_events);
    report.des_committed_event_digest = solved.committed_event_digest;
    report.des_max_committed_events = run.max_committed_events;
    report.des_max_same_time_commits = run.max_same_time_commits;
    if (!stream_commits)
        for (const auto &record : report.des_committed_events)
            index_commit(record);
    DenseRuntime::finalize_report(output, runtime_plan, modules, stages, stage_location,
                                  buffers, retired_fragment_count, demands.size(), commits);
    return output;
}
} // namespace TileSim::Core
