#include "DenseRuntimeReport.h"
#include "NativeWaitFeedback.h"
#include "S6_Fabric/FlowDesFabricModule.h"
#include "S6_Fabric/SueFabricModule.h"
#include <algorithm>

namespace TileSim::Core::DenseRuntime {

void CommitIndex::record_commit(const SimulationEventIngressRecord &record, const S7HostResult &output,
                                bool stream_commits) {
    const auto &report = output.resource_semantic_report;
    ++commit_count;
    const auto &e = record.event;
    if (!stream_commits) {
        committed_control_times.emplace(e.event_id, e.event_time_ps);
    } else {
        // KV controls are executed synchronously by their owning transition.
        // Index only the referenced commit, after the DES checks succeed.
        while (scanned_operations < report.operations.size()) {
            const auto &attrs = report.operations[scanned_operations++].attributes;
            const auto id = attrs.find("committed_control_event_id");
            if (id != attrs.end() && id->second == e.event_id)
                committed_control_times.emplace(e.event_id, e.event_time_ps);
        }
    }
    if (e.event_kind == "stage_complete")
        completed_at.emplace(e.subject_id, e.event_time_ps);
    if (e.event_kind == "network_complete")
        completed_network.insert(e.subject_id);
}

void finalize_report(
    S7HostResult &output, const Plan &plan,
    const std::map<std::string, std::unique_ptr<Fabric::IFabricModule>> &modules,
    const std::map<std::string, std::vector<FragmentResourceIntent>> &stages,
    const std::map<std::string, std::pair<std::string, size_t>> &stage_location,
    const Execution::FragmentBufferState &buffers, size_t retired_fragment_count,
    size_t demand_count, const CommitIndex &commits) {
    auto &execution = output.execution_result;
    auto &report = output.resource_semantic_report;
    const auto &runtime_events = execution.runtime_event_trace;
    const auto &input = plan.input;
    const auto &p = plan.p;
    const auto &completed_at = commits.completed_at;
    const auto &committed_control_times = commits.committed_control_times;
    for (const auto &[id, module] : modules) {
        module->validate_execution_complete();
        report.fabric_module_stats[id] = module->collect_stats();
        const auto *sue_online = dynamic_cast<const Fabric::SueFabricModule *>(module.get());
        if (sue_online && sue_online->async_enabled()) {
            const auto record = std::find_if(report.fabric_timeline.begin(),report.fabric_timeline.end(),[domain_id=id](const auto &r){return r.domain_id == domain_id;});
            if(record != report.fabric_timeline.end()) record->resource_annotations["sue_online_evidence"] = sue_online->online_evidence_json();
        }
        const auto *flow = dynamic_cast<const Fabric::FlowDesFabricModule *>(module.get());
        if (flow && flow->async_enabled()) {
            const auto record = std::find_if(report.fabric_timeline.begin(),report.fabric_timeline.end(),
                [&domain_id = id](const auto &r) { return r.domain_id == domain_id; });
            if (record != report.fabric_timeline.end())
                record->resource_annotations["shared_link_evidence"] = flow->async_evidence_json();
        }
    }
    for (const auto &[id, module] : modules) {
        if (module->async_enabled() &&
            !dynamic_cast<const Fabric::FlowDesFabricModule *>(module.get()) &&
            !dynamic_cast<const Fabric::SueFabricModule *>(module.get())) {
            const auto record = std::find_if(report.fabric_timeline.begin(), report.fabric_timeline.end(),
                [domain_id = id](const auto &r) { return r.domain_id == domain_id; });
            if (record != report.fabric_timeline.end())
                record->resource_annotations["fabric_async_evidence"] = module->async_evidence_json();
        }
    }
    for(const auto& [domain_id,module]:modules)
        for(auto& record:report.fabric_timeline)if(record.domain_id==domain_id) {
            record.resource_annotations["network_state_solver"]=module->fidelity_level()==Fabric::FidelityLevel::Cycle ? "Cycle_RTL" :
                (module->fidelity_level()==Fabric::FidelityLevel::DES ? "DES" : "Analytical");
            record.resource_annotations["master_timeline"]="DES";
        }
    annotate_native_wait_feedback(report);
    execution.fabric_report.module_stats = report.fabric_module_stats;
    execution.range_fidelity_resolution =
        resolve_range_fidelity(input.range, input.requested_fidelity_tier);
    execution.has_range_fidelity_resolution = true;
    execution.has_runtime_event_trace = true;
    execution.runtime_event_summary = summarize(runtime_events);
    execution.runtime_request_summaries = summarize_by_request(runtime_events);
    execution.fabric_report.timeline = report.fabric_timeline;
    execution.fabric_report.fallback_reasons = report.fabric_fallback_reasons;
    // Resource housekeeping may continue after the last request completes.
    // Keep the execution/drain clock in report.completion_time_ps, while the
    // externally audited latency ends at observed request or transfer completion.
    uint64_t observed_finish_ps = 0;
    for (const auto &event : runtime_events.events)
        observed_finish_ps = std::max(observed_finish_ps, event.event_time_ps);
    for (const auto &record : report.fabric_timeline)
        observed_finish_ps = std::max(observed_finish_ps, record.finish_time_ps);
    execution.fabric_report.end_to_end_latency_us =
        static_cast<double>(observed_finish_ps) / 1e6;
    // Summarize only completed operations whose fragment completion was actually
    // committed on the master timeline. This is direct execution evidence, not
    // the legacy analytical peer-matching report.
    auto &memory = execution.memory_event_summary;
    auto &device_summary = execution.device_task_summary;
    auto &collective = execution.collective_phase_summary;
    if (completed_at.size() != stage_location.size() + retired_fragment_count ||
        commits.completed_network.size() != demand_count)
        throw std::runtime_error("DENSE_RESOURCE_EVIDENCE_INCOMPLETE");
    for (auto &op : report.operations) {
        const auto location = stage_location.find(op.contract.fragment_id);
        if (location == stage_location.end())
            continue;
        for (const auto &output :
             stages.at(location->second.first).at(location->second.second).buffer_outputs) {
            const auto &id = output.pool_id;
            op.attributes["buffer_run_peak_bytes::" + id] = std::to_string(buffers.peak(id));
            op.attributes["buffer_final_occupied_bytes::" + id] = std::to_string(buffers.used(id));
            if(op.attributes.count("output_admission_policy")) {
                const auto &intent=stages.at(location->second.first).at(location->second.second);
                uint64_t data_ready=0,gate_ready=0;
                for(const auto &parent:intent.fragment.dependency_fragment_ids)data_ready=std::max(data_ready,completed_at.at(parent));
                for(const auto &parent:intent.scheduling_dependency_fragment_ids)gate_ready=std::max(gate_ready,completed_at.at(parent));
                op.attributes["output_admission_data_ready_ps"]=std::to_string(data_ready);
                op.attributes["output_admission_gate_ready_ps"]=std::to_string(gate_ready);
                op.attributes["output_admission_wait_ps"]=std::to_string(gate_ready>data_ready?gate_ready-data_ready:0);
            }
        }
    }
    std::map<std::string, const ResourceOperationRecord *> final_operations;
    for (auto &op : report.operations) {
        const auto previous = final_operations.find(op.contract.operation_id);
        // Keep submission identity and phase on later completion records as well as summaries.
        // Completion-owned attributes win; preserve each raw transition and its timestamps.
        if (previous != final_operations.end())
            for (const auto &[name, value] : previous->second->attributes)
                op.attributes.emplace(name, value);
        final_operations[op.contract.operation_id] = &op;
    }
    for (const auto &[id, operation] : final_operations) {
        (void)id;
        const auto &op = *operation;
        const bool release =
            op.contract.resource_kind == "kv_cache" && op.operation_kind == "release";
        const auto control = op.attributes.find("committed_control_event_id");
        const bool committed_control =
            control != op.attributes.end() && op.contract.resource_kind == "kv_cache" &&
            committed_control_times.count(control->second) &&
            committed_control_times.at(control->second) == op.completion_time_ps;
        const auto completion = completed_at.find(op.contract.fragment_id);
        if (op.state != "completed" || op.completion_time_ps < op.start_time_ps ||
            op.completion_time_ps > report.completion_time_ps ||
            (!committed_control &&
             (completion == completed_at.end() || completion->second < op.completion_time_ps)))
            throw std::runtime_error("DENSE_RESOURCE_EVIDENCE_UNCOMMITTED");
        if (op.contract.resource_kind == "kv_cache") {
            ++memory.total_events;
            memory.total_memory_bytes += op.contract.bytes;
            memory.kv_allocation_events += op.operation_kind == "allocate";
            memory.kv_growth_events += op.operation_kind == "grow";
            memory.dependency_linked_events += !release;
        } else if (op.contract.resource_kind == "device") {
            ++device_summary.total_tasks;
            device_summary.prefill_tasks += op.attributes.at("execution_phase") == "prefill";
            device_summary.decode_tasks += op.attributes.at("execution_phase") == "decode";
            device_summary.total_input_bytes += op.contract.bytes;
            device_summary.tasks_with_device_profile += op.attributes.count("profile_id");
            device_summary.stream_annotated_tasks += op.attributes.count("stream_id");
            device_summary.dependency_linked_tasks += 1;
            device_summary.total_estimated_latency_us +=
                static_cast<double>(
                    op.attributes.count("kernel_service_attribution_ps")
                        ? std::stoull(op.attributes.at("kernel_service_attribution_ps"))
                        : op.completion_time_ps - op.start_time_ps) / 1e6;
        } else if (op.contract.resource_kind == "collective") {
            ++collective.total_phases;
            collective.allreduce_phases += op.operation_kind == "allreduce";
            collective.allgather_phases += op.operation_kind == "allgather";
            collective.dependency_linked_phases += 1;
            collective.multi_participant_phases += plan.tp > 1;
            collective.total_message_size_bytes += op.contract.bytes;
        }
    }
    memory.has_events = memory.total_events != 0;
    memory.dependencies_ordered = memory.has_events;
    memory.has_des_event_evidence = memory.has_events;
    device_summary.has_tasks = device_summary.total_tasks != 0;
    device_summary.dependencies_ordered = device_summary.has_tasks;
    device_summary.has_des_task_evidence = device_summary.has_tasks;
    collective.has_phases = collective.total_phases != 0;
    collective.dependencies_ordered = collective.has_phases;
    collective.has_des_phase_evidence = collective.has_phases;
    execution.has_memory_event_summary = true;
    execution.has_device_task_summary = true;
    execution.has_collective_phase_summary = true;
    execution.has_dense_resource_evidence = memory.has_events && device_summary.has_tasks;
    output.has_resource_semantic_report = true;
    output.event_log = {
        "Dense GQA/SwiGLU model demand executed through device, KV, collective and global DES.",
        "Homogeneous TP rank representative; analytical device timing; no real calibration claim.",
        "model_profile=" + dense_execution_profile_json(p)};
    if (plan.estimate_exceeded)
        output.event_log.push_back("The per-member estimate exceeded the ceiling; the DES kernel enforced the same ceiling on committed events.");
}

} // namespace TileSim::Core::DenseRuntime
