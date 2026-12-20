#include "Core/TextSupport.h"
#include "Core/DenseStateArchive.h"
#include "Core/DeterministicDesKernel.h"
#include "Core/LayerAdapters.h"
#include "Core/S2ResourceLowering.h"
#include "S6_Fabric/SueSystemCFabricModule.h"
#include "S6_Fabric/CreditLinkCycleModel.h"

#include <algorithm>
#include <cctype>
#include <limits>
#include <set>
#include <sstream>

namespace TileSim {
namespace Core {

std::string to_string(const ResourceFeedbackKind kind) {
    switch (kind) {
    case ResourceFeedbackKind::OperationCompleted:
        return "operation_completed";
    case ResourceFeedbackKind::KvPressureChanged:
        return "kv_pressure_changed";
    case ResourceFeedbackKind::DataReady:
        return "data_ready";
    case ResourceFeedbackKind::PdHandoffReady:
        return "pd_handoff_ready";
    case ResourceFeedbackKind::CollectiveCompleted:
        return "collective_completed";
    case ResourceFeedbackKind::ModelExecutionCallCompleted:
        return "model_execution_call_completed";
    case ResourceFeedbackKind::NetworkBackpressureChanged:
        return "network_backpressure_changed";
    }
    return "unknown";
}

ContractResult validate_resource_feedback(const ResourceFeedback &feedback) {
    if (feedback.request_id.empty()) {
        return contract_fail_closed(ErrorCategory::ContractViolation,
                                    "RESOURCE_FEEDBACK_REQUEST_MISSING",
                                    "resource feedback must identify its request", "request_id");
    }
    if (feedback.model_execution_call_id.empty()) {
        return contract_fail_closed(ErrorCategory::ContractViolation,
                                    "RESOURCE_FEEDBACK_CALL_MISSING",
                                    "resource feedback must identify its model execution call",
                                    "model_execution_call_id");
    }
    if (feedback.feedback_id.empty()) {
        return contract_fail_closed(ErrorCategory::ContractViolation,
                                    "RESOURCE_FEEDBACK_ID_MISSING",
                                    "resource feedback must have a stable feedback identity",
                                    "feedback_id");
    }
    if (feedback.kind == ResourceFeedbackKind::ModelExecutionCallCompleted) {
        if (feedback.fragment_id.empty() && feedback.resource_operation_id.empty()) {
            return contract_fail_closed(
                ErrorCategory::ContractViolation, "RESOURCE_FEEDBACK_SOURCE_MISSING",
                "model-call completion must retain a source operation or fragment reference",
                "resource_operation_id");
        }
    } else if (feedback.fragment_id.empty()) {
        return contract_fail_closed(ErrorCategory::ContractViolation,
                                    "RESOURCE_FEEDBACK_FRAGMENT_MISSING",
                                    "resource feedback must identify its execution fragment",
                                    "fragment_id");
    }
    if (feedback.kind == ResourceFeedbackKind::DataReady ||
        feedback.kind == ResourceFeedbackKind::PdHandoffReady) {
        if (feedback.resource_operation_id.empty() && feedback.network_demand_id.empty()) {
            return contract_fail_closed(
                ErrorCategory::ContractViolation, "RESOURCE_FEEDBACK_SOURCE_MISSING",
                "data readiness must retain its resource operation or network demand reference",
                "resource_operation_id");
        }
        if (!feedback.transfer_purpose.empty() &&
            (feedback.resource_operation_id.empty() || feedback.network_demand_id.empty() ||
             feedback.source_rank_id.empty() || feedback.destination_rank_id.empty() ||
             feedback.source_device_id.empty() || feedback.destination_device_id.empty() ||
             feedback.page_ids.empty() ||
             (feedback.kind == ResourceFeedbackKind::PdHandoffReady &&
              (feedback.transfer_purpose != "pd_handoff" || feedback.pd_handoff_id.empty() ||
               feedback.disaggregation_group_id.empty()))))
            return contract_fail_closed(
                ErrorCategory::ContractViolation, "KV_TRANSFER_FEEDBACK_LINEAGE_INCOMPLETE",
                "rank-local KV readiness needs operation, demand, page and endpoint lineage",
                "network_demand_id");
    }
    return contract_success();
}

ContractResult normalize_resource_feedback(ResourceFeedback &feedback) {
    if (feedback.resource_operation_id.empty() && !feedback.subject_id.empty()) {
        feedback.resource_operation_id = feedback.subject_id;
    }
    if (feedback.subject_id.empty()) {
        feedback.subject_id = !feedback.resource_operation_id.empty()
                                  ? feedback.resource_operation_id
                                  : feedback.model_execution_call_id;
    }
    if (feedback.feedback_id.empty()) {
        std::ostringstream id;
        id << to_string(feedback.kind) << "::" << feedback.request_id << "::"
           << feedback.model_execution_call_id << "::" << feedback.fragment_id << "::"
           << feedback.resource_operation_id << "::" << feedback.network_demand_id << "::"
           << feedback.event_time_ps;
        if (!feedback.feedback_domain.empty()) id << "::" << feedback.feedback_domain;
        feedback.feedback_id = id.str();
    }
    return validate_resource_feedback(feedback);
}

namespace {

Fabric::TransferRequest gpu_transfer_request(const GpuCommunicationDemandBatch &batch,
                                             const CommunicationDemandContract &demand,
                                             const std::string &domain_id) {
    Fabric::TransferRequest transfer;
    transfer.request_id = batch.task_id;
    transfer.collective_id = demand.resource_operation_id;
    transfer.phase_id = demand.demand_id;
    transfer.collective_type = batch.communication_kind;
    transfer.collective_role = "gpu_in_loop_flow";
    transfer.src_endpoints = {demand.source_endpoint};
    transfer.dst_endpoints = {demand.destination_endpoint};
    transfer.message_bytes = static_cast<std::size_t>(demand.bytes);
    transfer.transport_hint = "gpu_in_loop";
    transfer.algorithm_hint = batch.communication_algorithm;
    transfer.path_hint = domain_id;
    transfer.participant_count = 2;
    transfer.collective_rounds = std::max<size_t>(1, batch.rounds.size());
    return transfer;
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

S7GpuCommunicationDemandIngress::S7GpuCommunicationDemandIngress()
    : initialization_result_(contract_fail_closed(
          ErrorCategory::DependencyUnavailable, "S7_GPU_COMMUNICATION_TOPOLOGY_REQUIRED",
          "S7 GPU communication execution requires an explicit S6 topology", "topology")),
      execution_state_(contract_success()) {}

S7GpuCommunicationDemandIngress::S7GpuCommunicationDemandIngress(Fabric::TopologySpec topology,
                                                                 const uint64_t initial_time_ps)
    : topology_(std::move(topology)), initialization_result_(contract_success()),
      execution_state_(contract_success()), logical_time_ps_(initial_time_ps) {
    if (topology_.domains.empty()) {
        initialization_result_ = contract_fail_closed(
            ErrorCategory::InvalidInput, "S7_GPU_COMMUNICATION_TOPOLOGY_INVALID",
            "S7 GPU communication topology requires at least one domain", "topology.domains");
        return;
    }

    Fabric::register_builtin_fabric_modules();
    std::set<std::string> domain_ids;
    for (const auto &domain : topology_.domains) {
        if (domain.domain_id.empty() || !domain_ids.insert(domain.domain_id).second) {
            initialization_result_ = contract_fail_closed(
                ErrorCategory::ContractViolation, "S7_GPU_COMMUNICATION_DOMAIN_INVALID",
                "S6 domains require unique nonempty identities", "topology.domains");
            fabric_modules_.clear();
            return;
        }
    }
    for (const auto &domain : topology_.domains) {
        const auto binding =
            std::find_if(topology_.module_bindings.begin(), topology_.module_bindings.end(),
                         [&](const Fabric::ModuleBindingSpec &candidate) {
                             return candidate.module_name == domain.module_binding;
                         });
        if (binding == topology_.module_bindings.end()) {
            fabric_module_initialization_errors_.emplace(
                domain.domain_id,
                contract_fail_closed(
                    ErrorCategory::ContractViolation, "S7_GPU_COMMUNICATION_BINDING_MISSING",
                    "the selected S6 domain does not reference a configured module binding",
                    domain.domain_id));
            continue;
        }
        auto module = Fabric::FabricRegistry::instance().create(binding->module_name);
        if (!module) {
            fabric_module_initialization_errors_.emplace(
                domain.domain_id, contract_fail_closed(ErrorCategory::DependencyUnavailable,
                                                       "S7_GPU_COMMUNICATION_MODULE_UNAVAILABLE",
                                                       "the selected S6 module is unavailable",
                                                       binding->module_name));
            continue;
        }
        module->load_domain_spec(domain, *binding, topology_);
        std::string reason;
        if (!module->validate_domain_spec(reason)) {
            fabric_module_initialization_errors_.emplace(
                domain.domain_id, contract_fail_closed(ErrorCategory::ContractViolation,
                                                       "S7_GPU_COMMUNICATION_MODULE_INVALID",
                                                       reason, domain.domain_id));
            continue;
        }
        fabric_modules_.emplace(domain.domain_id, std::move(module));
    }
}

ContractResult
S7GpuCommunicationDemandIngress::preflight(const GpuCommunicationDemandBatch &batch) const {
    if (!initialization_result_.succeeded()) {
        return initialization_result_;
    }
    if (!execution_state_.succeeded()) {
        return execution_state_;
    }
    ContractResult batch_result = validate_gpu_communication_demand_batch(batch);
    if (!batch_result.succeeded()) {
        return batch_result;
    }
    for (const auto &round : batch.rounds) {
        for (const auto &demand : round.demands) {
            const ContractResult *domain_initialization_error = nullptr;
            std::string transfer_preflight_failure;
            bool des_domain_ready = false;
            for (const auto &candidate : topology_.domains) {
                const auto contains = [&](const std::string &endpoint) {
                    return std::find(candidate.member_devices.begin(),
                                     candidate.member_devices.end(),
                                     endpoint) != candidate.member_devices.end();
                };
                if (!contains(demand.source_endpoint) || !contains(demand.destination_endpoint)) {
                    continue;
                }
                const auto module_error =
                    fabric_module_initialization_errors_.find(candidate.domain_id);
                if (module_error != fabric_module_initialization_errors_.end()) {
                    domain_initialization_error = &module_error->second;
                    continue;
                }
                const auto module = fabric_modules_.find(candidate.domain_id);
                if (module == fabric_modules_.end() ||
                    module->second->fidelity_level() != Fabric::FidelityLevel::DES) {
                    continue;
                }
                const auto transfer = gpu_transfer_request(batch, demand, candidate.domain_id);
                const std::string failure = module->second->preflight_transfer(transfer);
                if (Fabric::is_fatal_transfer_failure(failure)) {
                    transfer_preflight_failure = failure;
                    continue;
                }
                des_domain_ready = true;
                break;
            }
            if (!des_domain_ready && !transfer_preflight_failure.empty()) {
                return contract_fail_closed(
                    ErrorCategory::DependencyUnavailable, "S7_GPU_COMMUNICATION_ROUTE_UNAVAILABLE",
                    "S6 DES cannot route the GPU communication flow without side effects",
                    demand.demand_id + ":" + transfer_preflight_failure);
            }
            if (!des_domain_ready && domain_initialization_error != nullptr) {
                return *domain_initialization_error;
            }
            if (!des_domain_ready) {
                return contract_fail_closed(
                    ErrorCategory::UnsupportedFeature, "S7_GPU_COMMUNICATION_DES_DOMAIN_MISSING",
                    "GPU communication endpoints must share a configured S6 DES domain",
                    demand.demand_id);
            }
            if (demand.bytes > std::numeric_limits<std::size_t>::max()) {
                return contract_fail_closed(
                    ErrorCategory::InvalidInput, "S7_GPU_COMMUNICATION_BYTES_OVERFLOW",
                    "GPU communication bytes exceed the S6 transfer representation",
                    demand.demand_id);
            }
        }
    }
    return contract_success();
}

ContractResult S7GpuCommunicationDemandIngress::ingest(const GpuCommunicationDemandBatch &batch) {
    ContractResult preflight_result = preflight(batch);
    if (!preflight_result.succeeded()) {
        return preflight_result;
    }

    const auto resolve_domain = [&](const CommunicationDemandContract &demand) {
        return std::find_if(
            topology_.domains.begin(), topology_.domains.end(),
            [&](const Fabric::DomainSpec &candidate) {
                const auto contains = [&](const std::string &endpoint) {
                    return std::find(candidate.member_devices.begin(),
                                     candidate.member_devices.end(),
                                     endpoint) != candidate.member_devices.end();
                };
                const auto module = fabric_modules_.find(candidate.domain_id);
                if (!contains(demand.source_endpoint) || !contains(demand.destination_endpoint) ||
                    module == fabric_modules_.end() ||
                    module->second->fidelity_level() != Fabric::FidelityLevel::DES) {
                    return false;
                }
                const auto transfer = gpu_transfer_request(batch, demand, candidate.domain_id);
                return !Fabric::is_fatal_transfer_failure(
                    module->second->preflight_transfer(transfer));
            });
    };

    for (const auto &round : batch.rounds) {
        const uint64_t round_ready_time_ps = logical_time_ps_;
        uint64_t round_completion_time_ps = round_ready_time_ps;
        for (const auto &demand : round.demands) {
            const auto domain = resolve_domain(demand);
            const auto module = fabric_modules_.find(domain->domain_id);
            if (module == fabric_modules_.end()) {
                return contract_fail_closed(
                    ErrorCategory::InternalFailure, "S7_GPU_COMMUNICATION_MODULE_STATE_MISSING",
                    "the validated S6 domain has no live module instance", domain->domain_id);
            }

            const Fabric::TransferRequest transfer =
                gpu_transfer_request(batch, demand, domain->domain_id);
            Fabric::ExecutionContext context;
            context.logical_time_ps = round_ready_time_ps;
            context.request_id = batch.task_id;
            const Fabric::TransferResult transfer_result =
                module->second->execute_transfer(transfer, context);

            Fabric::ExecutionRecord record;
            record.request_id = batch.task_id;
            record.collective_id = transfer.collective_id;
            record.phase_id = transfer.phase_id;
            record.collective_algorithm = batch.communication_algorithm;
            record.collective_rounds = transfer.collective_rounds;
            record.participant_count = 2;
            record.module_id = module->second->module_id();
            record.domain_id = domain->domain_id;
            record.module_kind = Fabric::to_string(module->second->module_kind());
            record.fidelity_level = Fabric::to_string(module->second->fidelity_level());
            record.release_time_ps = round_ready_time_ps;
            record.start_time_ps = transfer_result.start_time_ps;
            record.finish_time_ps = transfer_result.finish_time_ps;
            record.queue_delay_ps = transfer_result.queue_delay_ps;
            record.serialization_delay_ps = transfer_result.serialization_delay_ps;
            record.congestion_delay_ps = transfer_result.congestion_delay_ps;
            record.service_busy_time_ps = transfer_result.service_busy_time_ps;
            record.elapsed_time_includes_queue_delay =
                transfer_result.elapsed_time_includes_queue_delay;
            record.has_service_busy_time = transfer_result.has_service_busy_time;
            copy_profile_lineage(transfer_result, record);
            record.actual_path = transfer_result.actual_path;
            record.link_endpoints = transfer_result.link_endpoints;
            record.execution_events = transfer_result.execution_events;
            record.retransmission_count = transfer_result.retransmission_count;
            record.flow_control_stall_count = transfer_result.flow_control_stall_count;
            record.resource_annotations["source_module"] = "gpu_participation";
            record.resource_annotations["gpu_task_id"] = batch.task_id;
            record.resource_annotations["gpu_collective_round"] = std::to_string(round.round_index);
            if (!transfer_result.fallback_reason.empty()) {
                record.resource_annotations["fabric_condition"] = transfer_result.fallback_reason;
            }
            fabric_timeline_.push_back(std::move(record));

            if (Fabric::is_fatal_transfer_failure(transfer_result.fallback_reason) ||
                transfer_result.finish_time_ps <= transfer_result.start_time_ps) {
                logical_time_ps_ = std::max(logical_time_ps_, transfer_result.finish_time_ps);
                execution_state_ = contract_fail_closed(
                    ErrorCategory::DependencyUnavailable,
                    "S7_GPU_COMMUNICATION_S6_EXECUTION_FAILED",
                    "S6 DES did not produce a valid GPU communication-flow completion",
                    demand.demand_id + ":" + transfer_result.fallback_reason, true);
                return execution_state_;
            }
            accepted_demands_.push_back(demand);
            round_completion_time_ps =
                std::max(round_completion_time_ps, transfer_result.finish_time_ps);
        }
        logical_time_ps_ = round_completion_time_ps;
    }
    return contract_success();
}

const ContractResult &S7GpuCommunicationDemandIngress::initialization_result() const noexcept {
    return initialization_result_;
}

const ContractResult &S7GpuCommunicationDemandIngress::execution_state() const noexcept {
    return execution_state_;
}

const std::vector<CommunicationDemandContract> &
S7GpuCommunicationDemandIngress::accepted_demands() const noexcept {
    return accepted_demands_;
}

const std::vector<Fabric::ExecutionRecord> &
S7GpuCommunicationDemandIngress::fabric_timeline() const noexcept {
    return fabric_timeline_;
}

uint64_t S7GpuCommunicationDemandIngress::logical_time_ps() const noexcept {
    return logical_time_ps_;
}

Device::GpuParticipationExecutionResult S7Host::execute_gpu_participation(
    const GpuParticipationRequest &request,
    const std::shared_ptr<Device::IGpuTaskExecutionAdapter> &execution_adapter,
    const std::shared_ptr<IGpuCommunicationDemandSink> &communication_sink,
    const std::shared_ptr<IGpuObservationEvidenceSink> &observation_sink,
    const GpuNetworkObservation *observation) const {
    Device::GpuParticipationExecutor executor(execution_adapter, communication_sink,
                                              observation_sink);
    return executor.execute(request, observation);
}

namespace {
void discard_staged_outputs(ResourceSemanticStepResult &output) {
    output.operations.clear();
    output.network_demands.clear();
    output.feedback.clear();
}

std::string annotation_runtime_request_id(const S2CollectiveAnnotation &annotation) {
    if (!annotation.request_id.empty()) {
        return annotation.request_id;
    }
    constexpr const char *collective_suffix = "::collective";
    if (annotation.collective_id.size() > std::char_traits<char>::length(collective_suffix) &&
        annotation.collective_id.compare(
            annotation.collective_id.size() - std::char_traits<char>::length(collective_suffix),
            std::char_traits<char>::length(collective_suffix), collective_suffix) == 0) {
        return annotation.collective_id.substr(
            0, annotation.collective_id.size() - std::char_traits<char>::length(collective_suffix));
    }
    return {};
}

std::string resource_request_id(const std::string &trace_identity, const S2ExecutionNode &node,
                                const S2CollectiveAnnotation &annotation,
                                const size_t annotation_index) {
    const std::string runtime_request_id = annotation_runtime_request_id(annotation);
    const std::string owner =
        !node.disaggregation_group_id.empty()
            ? node.disaggregation_group_id
            : (runtime_request_id.empty()
                   ? node.node_id + "::annotation_" + std::to_string(annotation_index)
                   : runtime_request_id);
    return trace_identity + "::request::" + owner;
}

std::string runtime_model_call_id(const std::string &trace_identity,
                                  const S2ExecutionNode &node) {
    return node.model_execution_call_id.empty()
               ? trace_identity + "::model_call::" + node.node_id
               : node.model_execution_call_id;
}

SimulationEventIngressRecord
make_resource_des_event(const SimulationEventOrigin origin, const StableSimulationBoundary boundary,
                        const std::string &event_id, const std::string &subject_id,
                        const std::string &event_kind, const uint64_t event_time_ps,
                        std::vector<std::string> dependencies = {}) {
    SimulationEventIngressRecord record;
    record.origin = origin;
    record.boundary = boundary;
    record.event.header.contract_kind = "simulation_event";
    record.event.header.object_id = event_id;
    record.event.event_id = event_id;
    record.event.subject_id = subject_id;
    record.event.event_kind = event_kind;
    record.event.event_time_ps = event_time_ps;
    record.event.dependency_event_ids = std::move(dependencies);
    return record;
}

size_t saturating_add(const size_t lhs, const size_t rhs) {
    return rhs > std::numeric_limits<size_t>::max() - lhs ? std::numeric_limits<size_t>::max()
                                                          : lhs + rhs;
}

size_t saturating_multiply(const size_t lhs, const size_t rhs) {
    return lhs != 0 && rhs > std::numeric_limits<size_t>::max() / lhs
               ? std::numeric_limits<size_t>::max()
               : lhs * rhs;
}

ResourceDesEventBudget derive_resource_des_event_budget_impl(const S2ExecutionTrace &trace) {
    // Every node contributes submit, optional device-ready, and completion events. Each ring step and each
    // possible KV transfer contributes one demand-ready and one demand-completion event. The host
    // currently lowers collectives to an unchunked ring, whose all-reduce plan is the worst case at
    // 2 * participants * (participants - 1) steps. Two extra transfer slots cover KV migration and
    // release per annotation without tying the DES safety budget to the kernel's small defaults.
    size_t demand_upper_bound = 0;
    for (const auto &node : trace.nodes) {
        for (const auto &annotation : node.collectives) {
            const size_t participants = annotation.participants.size();
            const size_t ring_steps =
                participants > 1
                    ? saturating_multiply(2, saturating_multiply(participants, participants - 1))
                    : 0;
            demand_upper_bound = saturating_add(demand_upper_bound, saturating_add(ring_steps, 2));
        }
    }
    size_t event_upper_bound = 1;
    event_upper_bound =
        saturating_add(event_upper_bound, saturating_multiply(3, trace.nodes.size()));
    event_upper_bound =
        saturating_add(event_upper_bound, saturating_multiply(2, demand_upper_bound));

    ResourceDesEventBudget budget;
    budget.max_committed_events = std::max<size_t>(100000, event_upper_bound);
    budget.max_same_time_commits = std::max<size_t>(10000, event_upper_bound);
    return budget;
}
} // namespace

ResourceDesEventBudget derive_resource_des_event_budget(const S2ExecutionTrace &trace) {
    return derive_resource_des_event_budget_impl(trace);
}

TileSim::S4::DeviceResourceStateMachine &S7Host::device_for(const std::string &placement) {
    if (placement.empty())
        return device_;
    const auto selected = placement_profiles_.find(placement);
    return placed_devices_
        .try_emplace(placement,
                     selected == placement_profiles_.end() ? device_profile_ : selected->second)
        .first->second;
}

S7Host::S7Host()
    : S7Host(TileSim::Memory::KVCacheStateMachineConfig{}, TileSim::S4::DeviceResourceProfile{}) {}

S7Host::S7Host(TileSim::Memory::KVCacheStateMachineConfig kv_config,
               TileSim::S4::DeviceResourceProfile device_profile,
               std::map<std::string, TileSim::S4::DeviceResourceProfile> placement_profiles)
    : kv_config_(kv_config), device_profile_(device_profile),
      placement_profiles_(std::move(placement_profiles)), kv_cache_(std::move(kv_config)),
      device_(std::move(device_profile)) {}

ResourceSemanticStepResult
S7Host::apply_kv_cache_control(const TileSim::Memory::KVCacheOperation &operation) noexcept {
    ResourceSemanticStepResult output;
    const auto kv_result = kv_cache_.apply(operation);
    output.operations = kv_result.operations;
    output.network_demands = kv_result.network_demands;
    output.feedback = kv_result.feedback;
    for (auto &feedback : output.feedback) {
        if (!normalize_resource_feedback(feedback).succeeded()) {
            output.result = contract_fail_closed(
                ErrorCategory::ContractViolation, "RESOURCE_FEEDBACK_INVALID",
                "KV feedback cannot be attached to a stable request-level lineage",
                feedback.subject_id);
            return output;
        }
    }
    if (!kv_result.succeeded()) {
        output.result = kv_result.result;
        return output;
    }
    resource_global_time_ps_ = std::max(resource_global_time_ps_, operation.event_time_ps);
    output.result = contract_success();
    return output;
}

ContractResult S7Host::extend_resource_call(const std::string &call_id, uint64_t additional_fragments) noexcept {
    const auto found = resource_calls_.find(call_id);
    if (found == resource_calls_.end() || found->second.completion_emitted || !additional_fragments ||
        found->second.expected_fragment_count > 10000000 || additional_fragments > 10000000 - found->second.expected_fragment_count)
        return contract_fail_closed(ErrorCategory::ContractViolation, "RESOURCE_CALL_EXTENSION_INVALID",
                                    "only an unfinished call can admit bounded post-router fragments", call_id);
    found->second.expected_fragment_count += additional_fragments;
    return contract_success();
}

void S7Host::append_resource_call_completion_if_ready(const std::string &call_id,
                                                      std::vector<ResourceFeedback> &feedback) {
    auto call_it = resource_calls_.find(call_id);
    if (call_it == resource_calls_.end() || call_it->second.completion_emitted ||
        call_it->second.fragment_ids.size() != call_it->second.expected_fragment_count) {
        return;
    }
    uint64_t completion_time = 0;
    std::string request_id;
    for (const std::string &fragment_id : call_it->second.fragment_ids) {
        const auto fragment_it = resource_fragments_.find(fragment_id);
        if (fragment_it == resource_fragments_.end() || fragment_it->second.kv_pending ||
            fragment_it->second.deferred_device_task.has_value() ||
            fragment_it->second.deferred_collective_operation.has_value() ||
            fragment_it->second.collective_pending) {
            return;
        }
        completion_time = std::max(completion_time, fragment_it->second.completion_time_ps);
        if (request_id.empty()) {
            request_id = fragment_it->second.request_id;
        }
    }
    call_it->second.completion_emitted = true;
    ResourceFeedback completion{ResourceFeedbackKind::ModelExecutionCallCompleted,
                                request_id,
                                "",
                                call_id,
                                call_id,
                                completion_time,
                                false,
                                "all_fragment_resource_dependencies_completed"};
    const auto first_fragment = call_it->second.fragment_ids.begin();
    if (first_fragment != call_it->second.fragment_ids.end()) {
        completion.fragment_id = *first_fragment;
        const auto fragment_it = resource_fragments_.find(*first_fragment);
        if (fragment_it != resource_fragments_.end()) {
            completion.batch_id = fragment_it->second.batch_id;
            completion.iteration_id = fragment_it->second.iteration_id;
        }
    }
    normalize_resource_feedback(completion);
    feedback.push_back(std::move(completion));
}

void S7Host::retire_completed_resource_call(const std::string &call_id,
                                            const uint64_t completion_time_ps) {
    const auto call = resource_calls_.find(call_id);
    if (call == resource_calls_.end() || !call->second.completion_emitted ||
        call->second.fragment_ids.size() != call->second.expected_fragment_count)
        throw std::runtime_error("RESOURCE_RETIRE_CALL_INCOMPLETE: " + call_id);
    for (const auto &id : call->second.fragment_ids) {
        const auto &fragment = resource_fragments_.at(id);
        if (fragment.model_execution_call_id != call_id ||
            fragment.completion_time_ps > completion_time_ps || fragment.kv_pending ||
            fragment.collective_pending || fragment.deferred_device_task ||
            fragment.deferred_collective_operation)
            throw std::runtime_error("RESOURCE_RETIRE_FRAGMENT_INCOMPLETE: " + id);
    }
    // Resource dependencies are validated on submission and scoped to a single
    // call. Device lanes, collective/Fabric state and resident KV remain owned
    // by their respective state machines.
    for (const auto &id : call->second.fragment_ids)
        resource_fragments_.erase(id);
    resource_calls_.erase(call);
}

ResourceSemanticStepResult
S7Host::submit_resource_intent(const FragmentResourceIntent &intent) noexcept {
    ResourceSemanticStepResult output;
    const auto &fragment = intent.fragment;
    if (fragment.fragment_id.empty() || fragment.request_id.empty() ||
        fragment.model_execution_call_id.empty() || intent.expected_fragment_count_for_call == 0) {
        output.result = contract_fail_closed(
            ErrorCategory::InvalidInput, "RESOURCE_INTENT_IDENTITY_INVALID",
            "resource intents require fragment, request, call, and expected-count identity",
            "intent");
        return output;
    }
    if (!intent.kv_operation.has_value() && !intent.device_task.has_value() &&
        !intent.collective_operation.has_value()) {
        output.result = contract_fail_closed(
            ErrorCategory::InvalidInput, "RESOURCE_INTENT_EMPTY",
            "each execution fragment must declare at least one resource operation",
            fragment.fragment_id);
        return output;
    }
    if (resource_fragments_.find(fragment.fragment_id) != resource_fragments_.end()) {
        output.result = contract_fail_closed(
            ErrorCategory::ContractViolation, "RESOURCE_FRAGMENT_DUPLICATE",
            "execution fragments may be submitted to resource semantics only once",
            fragment.fragment_id);
        return output;
    }
    uint64_t effective_ready_time_ps = intent.event_time_ps;
    for (const std::string &dependency_id : fragment.dependency_fragment_ids) {
        const auto dependency_it = resource_fragments_.find(dependency_id);
        if (dependency_id == fragment.fragment_id || dependency_it == resource_fragments_.end()) {
            output.result = contract_fail_closed(
                ErrorCategory::ContractViolation, "RESOURCE_FRAGMENT_DEPENDENCY_UNKNOWN",
                "resource fragment dependencies must reference previously submitted fragments",
                dependency_id);
            return output;
        }
        const ResourceFragmentProgress &dependency = dependency_it->second;
        if (dependency.request_id != fragment.request_id ||
            dependency.model_execution_call_id != fragment.model_execution_call_id) {
            output.result = contract_fail_closed(
                ErrorCategory::ContractViolation, "RESOURCE_FRAGMENT_DEPENDENCY_SCOPE_MISMATCH",
                "resource fragment dependencies must remain within one request and model call",
                dependency_id);
            return output;
        }
        if (dependency.kv_pending || dependency.deferred_device_task.has_value() ||
            dependency.deferred_collective_operation.has_value() || dependency.collective_pending) {
            output.result = contract_fail_closed(
                ErrorCategory::ContractViolation, "RESOURCE_FRAGMENT_DEPENDENCY_PENDING",
                "dependent resource intents must wait for predecessor resource completion",
                dependency_id, true);
            return output;
        }
        effective_ready_time_ps = std::max(effective_ready_time_ps, dependency.completion_time_ps);
    }
    if (effective_ready_time_ps < resource_global_time_ps_) {
        output.result = contract_fail_closed(
            ErrorCategory::ContractViolation, "RESOURCE_TIME_REGRESSION",
            "resource intent readiness cannot precede the committed global resource time",
            fragment.fragment_id);
        return output;
    }
    const auto call_it = resource_calls_.find(fragment.model_execution_call_id);
    if (call_it != resource_calls_.end() && call_it->second.expected_fragment_count != 0 &&
        call_it->second.expected_fragment_count != intent.expected_fragment_count_for_call) {
        output.result = contract_fail_closed(
            ErrorCategory::ContractViolation, "RESOURCE_CALL_FRAGMENT_COUNT_CHANGED",
            "all fragments of one model call must declare the same expected count",
            fragment.model_execution_call_id);
        return output;
    }
    if (call_it != resource_calls_.end() && call_it->second.expected_fragment_count != 0 &&
        (call_it->second.completion_emitted ||
         call_it->second.fragment_ids.size() >= call_it->second.expected_fragment_count)) {
        output.result = contract_fail_closed(
            ErrorCategory::ContractViolation, "RESOURCE_CALL_FRAGMENT_COUNT_EXCEEDED",
            "model-call submissions cannot exceed the declared fragment count",
            fragment.model_execution_call_id);
        return output;
    }

    std::optional<TileSim::Memory::KVCacheOperation> kv_operation;
    std::optional<TileSim::S4::DeviceResourceTask> device_task;
    std::optional<TileSim::Collective::CollectiveOperation> collective_operation;
    bool downstream_resources_deferred = false;

    if (intent.kv_operation.has_value()) {
        kv_operation = *intent.kv_operation;
        if (kv_operation->fragment_id != fragment.fragment_id ||
            kv_operation->request_id != fragment.request_id ||
            kv_operation->model_execution_call_id != fragment.model_execution_call_id) {
            output.result = contract_fail_closed(
                ErrorCategory::ContractViolation, "RESOURCE_KV_IDENTITY_MISMATCH",
                "KV operation identity must match its execution fragment", fragment.fragment_id);
            return output;
        }
        kv_operation->event_time_ps =
            std::max(kv_operation->event_time_ps, effective_ready_time_ps);
        downstream_resources_deferred =
            kv_operation->kind == TileSim::Memory::KVOperationKind::Migrate ||
            kv_operation->kind == TileSim::Memory::KVOperationKind::RemoteRead;
    }

    if (intent.device_task.has_value()) {
        device_task = *intent.device_task;
        if (device_task->fragment_id != fragment.fragment_id ||
            device_task->request_id != fragment.request_id ||
            device_task->model_execution_call_id != fragment.model_execution_call_id) {
            output.result = contract_fail_closed(
                ErrorCategory::ContractViolation, "RESOURCE_DEVICE_IDENTITY_MISMATCH",
                "device task identity must match its execution fragment", fragment.fragment_id);
            return output;
        }
        device_task->ready_time_ps =
            std::max(device_task->ready_time_ps, effective_ready_time_ps);
        if (!downstream_resources_deferred) {
            output.result = device_for(device_task->placement_id).preflight_submit(*device_task);
            if (!output.result.succeeded()) {
                return output;
            }
        }
    }

    if (intent.collective_operation.has_value()) {
        collective_operation = *intent.collective_operation;
        if (collective_operation->fragment_id != fragment.fragment_id ||
            collective_operation->request_id != fragment.request_id ||
            collective_operation->model_execution_call_id != fragment.model_execution_call_id) {
            output.result = contract_fail_closed(
                ErrorCategory::ContractViolation, "RESOURCE_COLLECTIVE_IDENTITY_MISMATCH",
                "collective identity must match its execution fragment", fragment.fragment_id);
            return output;
        }
        collective_operation->ready_time_ps =
            std::max(collective_operation->ready_time_ps, effective_ready_time_ps);
        if (!downstream_resources_deferred) {
            output.result = collective_.preflight_submit(*collective_operation);
            if (!output.result.succeeded()) {
                return output;
            }
        }
    }

    ResourceFragmentProgress progress;
    progress.request_id = fragment.request_id;
    progress.model_execution_call_id = fragment.model_execution_call_id;
    progress.batch_id = fragment.batch_id;
    progress.iteration_id = fragment.iteration_id;
    progress.completion_time_ps = effective_ready_time_ps;
    progress.dependency_fragment_ids = fragment.dependency_fragment_ids;

    if (kv_operation.has_value()) {
        const auto kv_result = kv_cache_.apply(*kv_operation);
        if (!kv_result.succeeded()) {
            output.result = kv_result.result;
            output.feedback = kv_result.feedback;
            return output;
        }
        output.operations.insert(output.operations.end(), kv_result.operations.begin(),
                                 kv_result.operations.end());
        output.network_demands.insert(output.network_demands.end(),
                                      kv_result.network_demands.begin(),
                                      kv_result.network_demands.end());
        output.feedback.insert(output.feedback.end(), kv_result.feedback.begin(),
                               kv_result.feedback.end());
        progress.kv_pending = !kv_result.network_demands.empty();
        for (const auto &demand : kv_result.network_demands) {
            resource_demand_routes_[demand.contract.demand_id] = {ResourceDemandOwner::KvCache,
                                                                  fragment.fragment_id};
        }
        for (const auto &feedback : kv_result.feedback) {
            progress.completion_time_ps =
                std::max(progress.completion_time_ps, feedback.event_time_ps);
        }
    }

    if (device_task.has_value()) {
        if (progress.kv_pending) {
            progress.deferred_device_task = std::move(*device_task);
        } else {
            const auto device_result = device_for(device_task->placement_id).submit(*device_task);
            if (!device_result.succeeded()) {
                discard_staged_outputs(output);
                output.result = device_result.result;
                return output;
            }
            output.operations.push_back(device_result.operation);
            output.feedback.push_back(device_result.completion_feedback);
            progress.completion_time_ps = std::max(progress.completion_time_ps,
                                                   device_result.completion_feedback.event_time_ps);
        }
    }

    if (collective_operation.has_value()) {
        if (progress.kv_pending) {
            progress.deferred_collective_operation = std::move(*collective_operation);
        } else {
            const auto collective_result = collective_.submit(*collective_operation);
            if (!collective_result.succeeded()) {
                discard_staged_outputs(output);
                output.result = collective_result.result;
                return output;
            }
            output.operations.push_back(collective_result.operation);
            output.network_demands.insert(output.network_demands.end(),
                                          collective_result.ready_demands.begin(),
                                          collective_result.ready_demands.end());
            progress.collective_pending = true;
            for (const auto &demand : collective_result.ready_demands) {
                resource_demand_routes_[demand.contract.demand_id] = {
                    ResourceDemandOwner::Collective, fragment.fragment_id};
            }
        }
    }

    auto &call = resource_calls_[fragment.model_execution_call_id];
    call.expected_fragment_count = intent.expected_fragment_count_for_call;
    call.fragment_ids.insert(fragment.fragment_id);
    resource_fragments_.emplace(fragment.fragment_id, std::move(progress));
    for (const auto &demand : output.network_demands) {
        resource_demand_ready_times_ps_[demand.contract.demand_id] =
            std::max(resource_global_time_ps_, demand.earliest_ready_time_ps);
    }
    for (auto &feedback : output.feedback) {
        const auto fragment_it = resource_fragments_.find(fragment.fragment_id);
        if (fragment_it != resource_fragments_.end()) {
            feedback.batch_id = fragment_it->second.batch_id;
            feedback.iteration_id = fragment_it->second.iteration_id;
        }
        if (!normalize_resource_feedback(feedback).succeeded()) {
            output.result = contract_fail_closed(
                ErrorCategory::ContractViolation, "RESOURCE_FEEDBACK_INVALID",
                "resource feedback cannot be attached to a stable request-level lineage",
                fragment.fragment_id);
            return output;
        }
    }
    resource_global_time_ps_ = std::max(resource_global_time_ps_, effective_ready_time_ps);
    append_resource_call_completion_if_ready(fragment.model_execution_call_id, output.feedback);
    output.result = contract_success();
    return output;
}

ResourceSemanticStepResult
S7Host::complete_resource_network_demand(const std::string &demand_id,
                                         const uint64_t completion_time_ps) noexcept {
    ResourceSemanticStepResult output;
    if (completed_resource_demand_ids_.count(demand_id) != 0U) {
        output.result = contract_fail_closed(
            ErrorCategory::ContractViolation, "RESOURCE_NETWORK_DEMAND_DUPLICATE_COMPLETION",
            "network demand completion cannot be committed more than once", demand_id);
        return output;
    }
    const auto route_it = resource_demand_routes_.find(demand_id);
    if (route_it == resource_demand_routes_.end()) {
        output.result = contract_fail_closed(
            ErrorCategory::ContractViolation, "RESOURCE_NETWORK_DEMAND_UNKNOWN",
            "network completion must reference a routed resource demand", demand_id);
        return output;
    }
    if (completion_time_ps < resource_global_time_ps_) {
        output.result = contract_fail_closed(
            ErrorCategory::ContractViolation, "RESOURCE_TIME_REGRESSION",
            "network completion cannot precede the committed global resource time",
            demand_id);
        return output;
    }
    const auto ready_it = resource_demand_ready_times_ps_.find(demand_id);
    if (ready_it != resource_demand_ready_times_ps_.end() &&
        completion_time_ps < ready_it->second) {
        output.result = contract_fail_closed(
            ErrorCategory::ContractViolation, "RESOURCE_NETWORK_COMPLETION_BEFORE_READY",
            "network completion cannot precede the demand ready time", demand_id);
        return output;
    }
    auto fragment_it = resource_fragments_.find(route_it->second.second);
    if (fragment_it == resource_fragments_.end()) {
        output.result =
            contract_fail_closed(ErrorCategory::InternalFailure, "RESOURCE_DEMAND_FRAGMENT_LOST",
                                 "resource demand lost its owning fragment", demand_id);
        return output;
    }
    if (route_it->second.first == ResourceDemandOwner::KvCache) {
        auto kv_candidate = kv_cache_;
        const auto placement = fragment_it->second.deferred_device_task
                                   ? fragment_it->second.deferred_device_task->placement_id : "";
        auto device_candidate = device_for(placement);
        auto collective_candidate = collective_;
        auto fragment_candidate = fragment_it->second;
        const auto kv_result = kv_candidate.complete_network_demand(demand_id, completion_time_ps);
        if (!kv_result.succeeded()) {
            output.result = kv_result.result;
            return output;
        }
        output.operations = kv_result.operations;
        output.feedback = kv_result.feedback;
        fragment_candidate.kv_pending = false;
        if (fragment_candidate.deferred_device_task.has_value()) {
            auto task = *fragment_candidate.deferred_device_task;
            task.ready_time_ps = std::max(task.ready_time_ps, completion_time_ps);
            const auto device_result = device_candidate.submit(task);
            if (!device_result.succeeded()) {
                output.operations.clear();
                output.feedback.clear();
                output.result = device_result.result;
                return output;
            }
            output.operations.push_back(device_result.operation);
            output.feedback.push_back(device_result.completion_feedback);
            fragment_candidate.completion_time_ps =
                std::max(fragment_candidate.completion_time_ps,
                         device_result.completion_feedback.event_time_ps);
            fragment_candidate.deferred_device_task.reset();
        }
        std::vector<NetworkDemandRecord> deferred_collective_demands;
        if (fragment_candidate.deferred_collective_operation.has_value()) {
            auto operation = *fragment_candidate.deferred_collective_operation;
            operation.ready_time_ps = std::max(operation.ready_time_ps, completion_time_ps);
            const auto collective_result = collective_candidate.submit(operation);
            if (!collective_result.succeeded()) {
                output.operations.clear();
                output.network_demands.clear();
                output.feedback.clear();
                output.result = collective_result.result;
                return output;
            }
            output.operations.push_back(collective_result.operation);
            output.network_demands = collective_result.ready_demands;
            deferred_collective_demands = collective_result.ready_demands;
            fragment_candidate.collective_pending = true;
            fragment_candidate.deferred_collective_operation.reset();
        }
        kv_cache_ = std::move(kv_candidate);
        device_for(placement) = std::move(device_candidate);
        collective_ = std::move(collective_candidate);
        fragment_it->second = std::move(fragment_candidate);
        for (const auto &demand : deferred_collective_demands) {
            resource_demand_routes_[demand.contract.demand_id] = {ResourceDemandOwner::Collective,
                                                                  route_it->second.second};
        }
    } else {
        const auto collective_result =
            collective_.complete_network_demand(demand_id, completion_time_ps);
        if (!collective_result.succeeded()) {
            output.result = collective_result.result;
            return output;
        }
        output.operations = collective_result.operations;
        output.network_demands = collective_result.newly_ready_demands;
        output.feedback = collective_result.feedback;
        for (const auto &demand : collective_result.newly_ready_demands) {
            resource_demand_routes_[demand.contract.demand_id] = {ResourceDemandOwner::Collective,
                                                                  route_it->second.second};
        }
        if (collective_result.collective_completed) {
            fragment_it->second.collective_pending = false;
        }
    }
    for (const auto &demand : output.network_demands) {
        resource_demand_ready_times_ps_[demand.contract.demand_id] =
            std::max(completion_time_ps, demand.earliest_ready_time_ps);
    }
    for (auto &feedback : output.feedback) {
        feedback.network_demand_id = demand_id;
        const auto fragment_progress = resource_fragments_.find(route_it->second.second);
        if (fragment_progress != resource_fragments_.end()) {
            feedback.batch_id = fragment_progress->second.batch_id;
            feedback.iteration_id = fragment_progress->second.iteration_id;
        }
        if (!normalize_resource_feedback(feedback).succeeded()) {
            output.result = contract_fail_closed(
                ErrorCategory::ContractViolation, "RESOURCE_FEEDBACK_INVALID",
                "network completion feedback cannot be attached to a stable lineage", demand_id);
            return output;
        }
    }
    fragment_it->second.completion_time_ps =
        std::max(fragment_it->second.completion_time_ps, completion_time_ps);
    const std::string call_id = fragment_it->second.model_execution_call_id;
    resource_demand_routes_.erase(route_it);
    resource_demand_ready_times_ps_.erase(demand_id);
    completed_resource_demand_ids_.insert(demand_id);
    resource_global_time_ps_ = std::max(resource_global_time_ps_, completion_time_ps);
    append_resource_call_completion_if_ready(call_id, output.feedback);
    output.result = contract_success();
    return output;
}

S7ResourceSemanticReport S7Host::execute_s2_resource_semantics(
    const SubsystemExecutionRequest &request,
    const std::map<std::string, uint64_t> &node_release_times_ps,
    const std::map<std::string, std::vector<std::string>> &completed_request_ids_by_node,
    const bool collect_detailed_evidence) const {
    S7ResourceSemanticReport report;
    if (request.s2_trace.nodes.empty()) {
        report.result = contract_success();
        report.invariant_report.result = contract_success();
        return report;
    }

    const std::string trace_identity =
        request.s2_trace.trace_name.empty() ? "s2_resource_trace" : request.s2_trace.trace_name;
    std::set<std::string> pd_groups_with_handoff;
    for (const auto &node : request.s2_trace.nodes) {
        if (!node.disaggregation_group_id.empty() && !node.kv_handoff_id.empty()) {
            pd_groups_with_handoff.insert(node.disaggregation_group_id);
        }
    }

    auto config = kv_config_;
    const bool has_declared_physical_kv_capacity = config.capacity_bytes != 0;
    uint64_t required_kv_capacity = 0;
    uint64_t projected_live_bytes = 0;
    uint64_t fragment_count = 0;
    std::map<std::string, uint64_t> projected_bytes_by_request;
    std::set<std::string> projected_handoff_ids;
    for (const auto &node : request.s2_trace.nodes) {
        if (node.collectives.size() > std::numeric_limits<uint64_t>::max() - fragment_count) {
            report.result = contract_fail_closed(
                ErrorCategory::InvalidInput, "RESOURCE_FRAGMENT_COUNT_OVERFLOW",
                "S2 resource lowering exceeds fragment-count accounting", node.node_id);
            return report;
        }
        fragment_count += static_cast<uint64_t>(node.collectives.size());
        for (size_t index = 0; index < node.collectives.size(); ++index) {
            const auto &annotation = node.collectives[index];
            if (annotation.tp_degree <= 0 ||
                annotation.participants.size() != static_cast<size_t>(annotation.tp_degree)) {
                report.result = contract_fail_closed(
                    ErrorCategory::InvalidInput, "RESOURCE_PARTICIPANT_COUNT_MISMATCH",
                    "S2 resource annotations require one participant per TP rank",
                    annotation.collective_id.empty() ? node.node_id : annotation.collective_id);
                return report;
            }
            const bool projected_migration =
                !node.kv_handoff_id.empty() && index == 0 &&
                projected_handoff_ids.insert(node.kv_handoff_id).second;
            if (annotation.message_size_bytes == 0 || config.page_size_bytes == 0 ||
                projected_migration) {
                continue;
            }
            const uint64_t page_count =
                1 + ((annotation.message_size_bytes - 1) / config.page_size_bytes);
            if (page_count > std::numeric_limits<uint64_t>::max() / config.page_size_bytes) {
                report.result = contract_fail_closed(
                    ErrorCategory::InvalidInput, "RESOURCE_KV_CAPACITY_OVERFLOW",
                    "S2 resource lowering exceeds KV capacity accounting", node.node_id);
                return report;
            }
            const uint64_t charged_bytes = page_count * config.page_size_bytes;
            const std::string owner_id =
                resource_request_id(trace_identity, node, annotation, index);
            if (projected_bytes_by_request[owner_id] >
                    std::numeric_limits<uint64_t>::max() - charged_bytes ||
                projected_live_bytes > std::numeric_limits<uint64_t>::max() - charged_bytes) {
                report.result = contract_fail_closed(
                    ErrorCategory::InvalidInput, "RESOURCE_KV_CAPACITY_OVERFLOW",
                    "S2 resource lowering exceeds KV capacity accounting", owner_id);
                return report;
            }
            projected_bytes_by_request[owner_id] += charged_bytes;
            projected_live_bytes += charged_bytes;
            required_kv_capacity = std::max(required_kv_capacity, projected_live_bytes);
        }

        const auto completed_it = completed_request_ids_by_node.find(node.node_id);
        if (completed_it == completed_request_ids_by_node.end()) {
            continue;
        }
        const bool preserve_for_pd_handoff =
            !node.disaggregation_group_id.empty() && node.kv_handoff_id.empty() &&
            pd_groups_with_handoff.find(node.disaggregation_group_id) !=
                pd_groups_with_handoff.end();
        if (preserve_for_pd_handoff) {
            continue;
        }
        for (const auto &completed_request_id : completed_it->second) {
            const auto annotation_it = std::find_if(
                node.collectives.begin(), node.collectives.end(), [&](const auto &annotation) {
                    return annotation_runtime_request_id(annotation) == completed_request_id;
                });
            if (annotation_it == node.collectives.end()) {
                report.result = contract_fail_closed(
                    ErrorCategory::ContractViolation, "RESOURCE_COMPLETION_REQUEST_UNMAPPED",
                    "runtime completion must map to an S2 request annotation",
                    completed_request_id);
                return report;
            }
            const size_t annotation_index =
                static_cast<size_t>(std::distance(node.collectives.begin(), annotation_it));
            const std::string owner_id =
                resource_request_id(trace_identity, node, *annotation_it, annotation_index);
            // Auto-provisioned capacity must remain safe when independent model-call branches
            // complete in a different order from the S2 trace vector. Keep the conservative
            // high-water projection instead of assuming that vector order is a serialization
            // guarantee. Explicit physical-capacity configurations still enforce their declared
            // limit and can produce pressure feedback.
            (void)owner_id;
        }
    }
    if (fragment_count == 0) {
        report.result = contract_success();
        report.invariant_report.result = contract_success();
        return report;
    }
    if (config.capacity_bytes == 0) {
        config.capacity_bytes = required_kv_capacity;
    }
    S7Host coordinator(config, device_profile_, placement_profiles_);
    Fabric::register_builtin_fabric_modules();
    std::map<std::string, std::unique_ptr<Fabric::IFabricModule>> fabric_modules;
    const S3MemoryTrace memory_evidence_trace = lower_s2_execution_to_s3_trace(request.s2_trace);
    const S4DeviceTrace device_evidence_trace = lower_s2_execution_to_s4_trace(request.s2_trace);
    std::map<std::string, const S3MemoryTraceEvent *> handoff_evidence_by_node;
    std::map<std::string, const S3MemoryTraceEvent *> memory_evidence_by_node;
    for (const auto &event : memory_evidence_trace.events) {
        auto &index = event.operation == "kv_handoff" ? handoff_evidence_by_node
                                                     : memory_evidence_by_node;
        index.emplace(event.node_id, &event);
    }
    std::map<std::string, const S4DeviceTraceTask *> device_evidence_by_node;
    for (const auto &task : device_evidence_trace.tasks) {
        device_evidence_by_node.emplace(task.node_id, &task);
    }
    std::map<std::string, const Fabric::DeviceSpec *> devices_by_id;
    std::map<std::string, std::string> first_device_by_group;
    for (const auto &device : request.topology.devices) {
        devices_by_id.emplace(device.device_id, &device);
        first_device_by_group.emplace(device.group_id, device.device_id);
    }
    std::map<std::string, std::string> first_participant_by_placement_group;
    for (const auto &node : request.s2_trace.nodes) {
        if (first_participant_by_placement_group.find(node.placement_group_id) !=
            first_participant_by_placement_group.end()) {
            continue;
        }
        const auto annotation_it =
            std::find_if(node.collectives.begin(), node.collectives.end(), [](const auto &item) {
                return !item.participants.empty();
            });
        if (annotation_it != node.collectives.end()) {
            first_participant_by_placement_group.emplace(node.placement_group_id,
                                                         annotation_it->participants.front());
        }
    }
    const auto resolve_endpoint = [&](const std::string &endpoint) {
        if (devices_by_id.find(endpoint) != devices_by_id.end())
            return endpoint;
        const auto group_it = first_device_by_group.find(endpoint);
        if (group_it != first_device_by_group.end())
            return group_it->second;
        const auto participant_it = first_participant_by_placement_group.find(endpoint);
        if (participant_it != first_participant_by_placement_group.end()) {
            if (devices_by_id.find(participant_it->second) != devices_by_id.end())
                return participant_it->second;
            const auto participant_group_it = first_device_by_group.find(participant_it->second);
            if (participant_group_it != first_device_by_group.end())
                return participant_group_it->second;
        }
        return std::string{};
    };
    const auto resolve_device_placements = [&](const S2ExecutionNode &node,
                                               const S2CollectiveAnnotation &annotation) {
        std::vector<std::string> placements;
        for (const auto &participant : annotation.participants) {
            const std::string resolved = resolve_endpoint(participant);
            if (!resolved.empty() &&
                std::find(placements.begin(), placements.end(), resolved) == placements.end())
                placements.push_back(resolved);
        }
        if (placements.empty() && annotation.tp_degree > 1) {
            for (const auto &device : request.topology.devices) {
                if (device.device_type != "GPU")
                    continue;
                placements.push_back(device.device_id);
                if (placements.size() >= static_cast<size_t>(annotation.tp_degree))
                    break;
            }
        }
        if (placements.empty()) {
            const std::string resolved = resolve_endpoint(node.placement_group_id);
            if (!resolved.empty())
                placements.push_back(resolved);
        }
        return placements;
    };
    const auto resolve_device_placement = [&](const S2ExecutionNode &node,
                                               const S2CollectiveAnnotation &annotation) {
        const auto placements = resolve_device_placements(node, annotation);
        if (!placements.empty())
            return placements.front();
        return annotation.participants.empty() ? std::string{} : annotation.participants.front();
    };
    std::map<std::string, const Fabric::ModuleBindingSpec *> bindings_by_name;
    for (const auto &binding : request.topology.module_bindings) {
        bindings_by_name.emplace(binding.module_name, &binding);
    }
    std::map<std::string, size_t> completed_kv_operation_by_fragment;
    std::map<std::string, size_t> completed_device_operation_by_fragment;
    std::map<std::string, std::string> device_scope_by_fragment;
    std::map<std::string, std::vector<std::string>> device_placements_by_fragment;
    // Resource fragments use a trace-scoped owner internally so that shared
    // resource state cannot collide across traces. Metrics, however, are
    // keyed by the runtime request identity. Keep this mapping at the hosted
    // boundary and apply it to every emitted operation, including local device
    // operations that never produce a fabric phase.
    std::map<std::string, std::string> runtime_request_id_by_fragment;
    for (const auto &node : request.s2_trace.nodes) {
        for (size_t index = 0; index < node.collectives.size(); ++index) {
            const std::string runtime_request_id =
                annotation_runtime_request_id(node.collectives[index]);
            if (!runtime_request_id.empty()) {
                runtime_request_id_by_fragment.emplace(
                    node.node_id + "::resource_" + std::to_string(index),
                    runtime_request_id);
            }
        }
    }
    const auto append_operations = [&](const std::vector<ResourceOperationRecord> &operations) {
        if (!collect_detailed_evidence) {
            return;
        }
        const size_t first_index = report.operations.size();
        report.operations.insert(report.operations.end(), operations.begin(), operations.end());
        for (size_t index = 0; index < operations.size(); ++index) {
            auto &operation = report.operations[first_index + index];
            const auto runtime_request_it =
                runtime_request_id_by_fragment.find(operation.contract.fragment_id);
            if (runtime_request_it != runtime_request_id_by_fragment.end()) {
                const std::string &runtime_request_id = runtime_request_it->second;
                // Normalize the public owner fields at the boundary. Keep the
                // trace-scoped owner only in internal fragment state; request
                // metrics and downstream exporters must see the runtime ID.
                operation.attributes["resource_owner_request_id"] = runtime_request_id;
                operation.attributes["request_id"] = runtime_request_id;
                if (operation.contract.resource_kind == "device") {
                    operation.attributes["data_request_id"] = runtime_request_id;
                }
            }
            if (operation.contract.resource_kind == "device") {
                const auto scope_it = device_scope_by_fragment.find(operation.contract.fragment_id);
                if (scope_it != device_scope_by_fragment.end())
                    operation.attributes["device_scope"] = scope_it->second;
                const auto placements_it = device_placements_by_fragment.find(operation.contract.fragment_id);
                if (placements_it != device_placements_by_fragment.end()) {
                    std::ostringstream placements;
                    for (size_t placement_index = 0; placement_index < placements_it->second.size();
                         ++placement_index) {
                        if (placement_index != 0)
                            placements << ',';
                        placements << placements_it->second[placement_index];
                    }
                    operation.attributes["placement_ids"] = placements.str();
                }
            }
            if (operation.state != "completed") {
                continue;
            }
            if (operation.contract.resource_kind == "kv_cache") {
                completed_kv_operation_by_fragment[operation.contract.fragment_id] =
                    first_index + index;
            } else if (operation.contract.resource_kind == "device") {
                completed_device_operation_by_fragment[operation.contract.fragment_id] =
                    first_index + index;
            }
        }
    };
    const auto execute_fabric_demand =
        [&](const NetworkDemandRecord &demand, const std::string &fragment_id,
            const std::string &source_node_id, uint64_t event_ps, uint64_t &completion_time) -> ContractResult {
        const auto handoff_evidence_it = handoff_evidence_by_node.find(source_node_id);
        const S3MemoryTraceEvent *handoff_evidence =
            handoff_evidence_it == handoff_evidence_by_node.end() ? nullptr
                                                                 : handoff_evidence_it->second;
        const auto resolve_endpoint = [&](const std::string &endpoint) {
            if (devices_by_id.find(endpoint) != devices_by_id.end()) {
                return endpoint;
            }
            const auto placement_it = first_participant_by_placement_group.find(endpoint);
            if (placement_it != first_participant_by_placement_group.end()) {
                return placement_it->second;
            }
            const auto group_device_it = first_device_by_group.find(endpoint);
            return group_device_it == first_device_by_group.end() ? endpoint
                                                                  : group_device_it->second;
        };
        const std::string source_endpoint = resolve_endpoint(demand.contract.source_endpoint);
        const std::string destination_endpoint =
            resolve_endpoint(demand.contract.destination_endpoint);
        const auto device_group = [&](const std::string &endpoint) {
            const auto device_it = devices_by_id.find(endpoint);
            return device_it == devices_by_id.end() ? std::string{}
                                                    : device_it->second->group_id;
        };
        const std::string source_group = device_group(source_endpoint);
        const std::string destination_group = device_group(destination_endpoint);
        const Fabric::FabricDomainKind preferred_kind =
            !source_group.empty() && source_group == destination_group
                ? Fabric::FabricDomainKind::ScaleUp
                : Fabric::FabricDomainKind::ScaleOut;
        const auto contains_endpoints = [&](const Fabric::DomainSpec &domain) {
            const auto contains = [&](const std::string &endpoint) {
                return std::find(domain.member_devices.begin(), domain.member_devices.end(),
                                 endpoint) != domain.member_devices.end();
            };
            return contains(source_endpoint) && contains(destination_endpoint);
        };
        auto domain_it = std::find_if(
            request.topology.domains.begin(), request.topology.domains.end(),
            [&](const Fabric::DomainSpec &domain) {
                return domain.domain_type == preferred_kind && contains_endpoints(domain);
            });
        if (domain_it == request.topology.domains.end()) {
            domain_it = std::find_if(request.topology.domains.begin(),
                                     request.topology.domains.end(), contains_endpoints);
        }
        if (domain_it == request.topology.domains.end()) {
            return contract_fail_closed(
                ErrorCategory::ContractViolation, "RESOURCE_FABRIC_DOMAIN_MISSING",
                "resource network demand endpoints must share a configured fabric domain",
                demand.contract.demand_id);
        }
        const auto load_module = [&](const Fabric::DomainSpec &domain,
                                     Fabric::IFabricModule *&selected) -> ContractResult {
            const auto binding_it = bindings_by_name.find(domain.module_binding);
            if (binding_it == bindings_by_name.end()) {
                return contract_fail_closed(
                    ErrorCategory::ContractViolation, "RESOURCE_FABRIC_BINDING_MISSING",
                    "resource network demand domain must reference a module binding",
                    domain.domain_id);
            }
            auto module_it = fabric_modules.find(domain.domain_id);
            if (module_it == fabric_modules.end()) {
                const Fabric::ModuleBindingSpec &binding = *binding_it->second;
                auto module = Fabric::FabricRegistry::instance().create(binding.module_name);
                if (!module) {
                    return contract_fail_closed(
                        ErrorCategory::UnsupportedFeature, "RESOURCE_FABRIC_MODULE_UNAVAILABLE",
                        "resource network demand requires an available fabric module",
                        binding.module_name);
                }
                module->load_domain_spec(domain, binding, request.topology);
                std::string reason;
                if (!module->validate_domain_spec(reason)) {
                    return contract_fail_closed(ErrorCategory::ContractViolation,
                                                "RESOURCE_FABRIC_DOMAIN_INVALID", reason,
                                                domain.domain_id);
                }
                module_it = fabric_modules.emplace(domain.domain_id, std::move(module)).first;
            }
            selected = module_it->second.get();
            return contract_success();
        };
        if (demand.contract.bytes > std::numeric_limits<size_t>::max()) {
            return contract_fail_closed(
                ErrorCategory::InvalidInput, "RESOURCE_FABRIC_BYTES_OVERFLOW",
                "resource network demand bytes exceed the fabric request representation",
                demand.contract.demand_id);
        }
        Fabric::TransferRequest transfer;
        transfer.request_id = demand.contract.resource_operation_id;
        if (demand.source_module == "kv_cache" && handoff_evidence != nullptr &&
            !handoff_evidence->handoff_id.empty()) {
            transfer.request_id = handoff_evidence->handoff_id;
        }
        const size_t request_marker = transfer.request_id.find("::collective");
        if (request_marker != std::string::npos) {
            transfer.request_id.resize(request_marker);
        }
        if (transfer.request_id.empty()) {
            transfer.request_id = demand.contract.demand_id;
        }
        // Invocation/collective IDs are not logical request IDs in phase replay.
        const auto runtime_owner = runtime_request_id_by_fragment.find(fragment_id);
        if (demand.source_module == "collective" && runtime_owner != runtime_request_id_by_fragment.end())
            transfer.request_id = runtime_owner->second;
        transfer.collective_id = demand.contract.resource_operation_id;
        transfer.phase_id = demand.contract.demand_id;
        transfer.collective_type = demand.collective_type;
        transfer.algorithm_hint = demand.algorithm_hint;
        transfer.concurrent_streams = demand.concurrent_streams;
        transfer.concurrent_flow_count =
            static_cast<size_t>(std::max<uint64_t>(1, demand.concurrent_flow_count));
        transfer.collective_rounds =
            static_cast<size_t>(std::max<uint64_t>(1, demand.collective_rounds));
        transfer.collective_role = demand.kv_handoff ? "kv_handoff" : demand.source_module;
        transfer.src_endpoints = {source_endpoint};
        transfer.dst_endpoints = {destination_endpoint};
        transfer.message_bytes = static_cast<size_t>(demand.contract.bytes);
        transfer.participant_count = 2;
        Fabric::bind_whole_group(transfer, demand.whole_group, *domain_it);
        Fabric::ExecutionContext context;
        context.logical_time_ps = demand.whole_group.empty()
            ? demand.earliest_ready_time_ps : std::max(event_ps, demand.earliest_ready_time_ps);
        context.request_id = transfer.request_id;
        Fabric::IFabricModule *module = nullptr;
        auto module_result = load_module(*domain_it, module);
        if (!module_result.succeeded()) {
            return module_result;
        }
        if (domain_it->failure_policy != "fail_closed" &&
            module->preflight_transfer(transfer) == "route_unavailable") {
            for (auto candidate = request.topology.domains.begin();
                 candidate != request.topology.domains.end(); ++candidate) {
                if (candidate == domain_it || !contains_endpoints(*candidate)) {
                    continue;
                }
                Fabric::IFabricModule *alternative = nullptr;
                if (load_module(*candidate, alternative).succeeded() &&
                    alternative->preflight_transfer(transfer).empty()) {
                    domain_it = candidate;
                    module = alternative;
                    break;
                }
            }
        }
        const Fabric::TransferResult transfer_result = module->execute_transfer(transfer, context);
        completion_time = transfer_result.finish_time_ps;
        const std::string &fallback_reason = transfer_result.fallback_reason;
        if (Fabric::is_fatal_transfer_failure(fallback_reason)) {
            // Preserve an unavailable route as explicit evidence even though no
            // successful fabric record is emitted.  The caller may promote this
            // run to a partial result, but must never treat it as a transfer.
            report.fabric_fallback_reasons.push_back(demand.contract.demand_id + ":" +
                                                     fallback_reason);
            std::string error_code = "RESOURCE_FABRIC_EXECUTION_FAILED";
            if (fallback_reason == "external_backend_unavailable") {
                error_code = "RESOURCE_FABRIC_EXTERNAL_BACKEND_UNAVAILABLE";
            } else if (fallback_reason == "external_backend_failure") {
                error_code = "RESOURCE_FABRIC_EXTERNAL_BACKEND_FAILURE";
            } else if (fallback_reason == "external_backend_contract_invalid") {
                error_code = "RESOURCE_FABRIC_EXTERNAL_BACKEND_CONTRACT_INVALID";
            } else if (fallback_reason == "retransmission_exhausted") {
                error_code = "RESOURCE_FABRIC_CONGESTION_RETRANSMISSION_EXHAUSTED";
            }
            return contract_fail_closed(
                ErrorCategory::DependencyUnavailable, error_code,
                "fabric backend did not produce a valid transfer completion",
                demand.contract.demand_id + ":" + fallback_reason, true);
        }
        if (!collect_detailed_evidence) {
            return contract_success();
        }

        Fabric::ExecutionRecord record;
        record.request_id = transfer.request_id;
        record.collective_id = transfer.collective_id;
        record.phase_id = transfer.phase_id;
        record.collective_algorithm = transfer.algorithm_hint;
        record.collective_rounds = transfer.collective_rounds;
        record.participant_count = transfer.participant_count;
        record.module_id = module->module_id();
        record.domain_id = domain_it->domain_id;
        record.module_kind = Fabric::to_string(module->module_kind());
        record.fidelity_level = Fabric::to_string(module->fidelity_level());
        record.release_time_ps = demand.earliest_ready_time_ps;
        record.start_time_ps = transfer_result.start_time_ps;
        record.finish_time_ps = transfer_result.finish_time_ps;
        record.queue_delay_ps = transfer_result.queue_delay_ps;
        record.serialization_delay_ps = transfer_result.serialization_delay_ps;
        record.congestion_delay_ps = transfer_result.congestion_delay_ps;
        record.service_busy_time_ps = transfer_result.service_busy_time_ps;
        copy_profile_lineage(transfer_result, record);
        record.elapsed_time_includes_queue_delay =
            transfer_result.elapsed_time_includes_queue_delay;
        record.has_service_busy_time = transfer_result.has_service_busy_time;
        record.actual_path = transfer_result.actual_path;
        record.link_endpoints = transfer_result.link_endpoints;
        record.execution_events = transfer_result.execution_events;
        record.retransmission_count = transfer_result.retransmission_count;
        record.flow_control_stall_count = transfer_result.flow_control_stall_count;
        record.resource_annotations = transfer_result.backend_annotations;
        record.resource_annotations["source_module"] = demand.source_module;
        record.resource_annotations["resource_convergence_status"] = "complete";
        const S3MemoryTraceEvent *memory_evidence = nullptr;
        if (demand.source_module == "kv_cache") {
            memory_evidence = handoff_evidence;
        } else {
            const auto memory_evidence_it = memory_evidence_by_node.find(source_node_id);
            if (memory_evidence_it != memory_evidence_by_node.end()) {
                memory_evidence = memory_evidence_it->second;
            }
        }
        if (memory_evidence != nullptr) {
            record.resource_annotations["s3_event_id"] = memory_evidence->event_id;
            record.resource_annotations["s3_operation"] = memory_evidence->operation;
            record.resource_annotations["s3_match_status"] = "matched";
            record.resource_annotations["s3_estimated_latency_us"] =
                std::to_string(memory_evidence->estimated_latency_us);
            if (demand.source_module == "kv_cache" &&
                (memory_evidence->operation == "kv_handoff" ||
                 !memory_evidence->handoff_id.empty())) {
                record.resource_annotations["transfer_kind"] = "pd_kv_handoff";
                record.resource_annotations["not_s5_collective"] = "true";
                record.resource_annotations["pd_handoff_id"] = memory_evidence->handoff_id;
                record.resource_annotations["pd_disaggregation_group_id"] =
                    memory_evidence->disaggregation_group_id;
                record.resource_annotations["pd_source_placement_group_id"] =
                    memory_evidence->source_placement_group_id;
                record.resource_annotations["pd_destination_placement_group_id"] =
                    memory_evidence->destination_placement_group_id;
            }
        }
        const auto device_evidence_it = device_evidence_by_node.find(source_node_id);
        if (device_evidence_it != device_evidence_by_node.end()) {
            const S4DeviceTraceTask &device_evidence = *device_evidence_it->second;
            record.resource_annotations["s4_task_id"] = device_evidence.task_id;
            record.resource_annotations["s4_match_status"] = "matched";
            record.resource_annotations["s4_estimated_latency_us"] =
                std::to_string(device_evidence.estimated_latency_us);
            record.resource_annotations["s4_device_profile"] = device_evidence.device_profile;
            record.resource_annotations["s4_stream_id"] = device_evidence.stream_id;
        }
        const auto annotate_operation = [&](const ResourceOperationRecord &operation) {
            const uint64_t latency_ps = operation.completion_time_ps >= operation.start_time_ps
                                            ? operation.completion_time_ps - operation.start_time_ps
                                            : 0;
            if (operation.contract.resource_kind == "kv_cache" &&
                memory_evidence == nullptr) {
                record.resource_annotations["s3_event_id"] = operation.contract.operation_id;
                record.resource_annotations["s3_operation"] = operation.operation_kind;
                record.resource_annotations["s3_match_status"] = "matched";
                record.resource_annotations["s3_estimated_latency_us"] =
                    std::to_string(static_cast<double>(latency_ps) / 1e6);
            } else if (operation.contract.resource_kind == "device") {
                record.resource_annotations["s4_task_id"] = operation.contract.operation_id;
                record.resource_annotations["s4_match_status"] = "matched";
                record.resource_annotations["s4_estimated_latency_us"] =
                    std::to_string(static_cast<double>(latency_ps) / 1e6);
                const auto profile_it = operation.attributes.find("profile_id");
                if (profile_it != operation.attributes.end()) {
                    record.resource_annotations["s4_device_profile"] = profile_it->second;
                }
                const auto stream_it = operation.attributes.find("stream_id");
                if (stream_it != operation.attributes.end()) {
                    record.resource_annotations["s4_stream_id"] = stream_it->second;
                }
            }
        };
        const auto completed_kv_it = completed_kv_operation_by_fragment.find(fragment_id);
        if (completed_kv_it != completed_kv_operation_by_fragment.end()) {
            annotate_operation(report.operations.at(completed_kv_it->second));
        }
        const auto completed_device_it = completed_device_operation_by_fragment.find(fragment_id);
        if (completed_device_it != completed_device_operation_by_fragment.end()) {
            annotate_operation(report.operations.at(completed_device_it->second));
        }
        if (!transfer_result.fallback_reason.empty()) {
            report.fabric_fallback_reasons.push_back(demand.contract.demand_id + ":" +
                                                     transfer_result.fallback_reason);
        }
        if (transfer_result.queue_delay_ps > 0 || transfer_result.congestion_delay_ps > 0) {
            Fabric::HotspotTicket hotspot;
            hotspot.hotspot_type =
                transfer_result.queue_delay_ps > transfer_result.congestion_delay_ps
                    ? "queue_delay"
                    : "congestion_delay";
            hotspot.resource_scope = domain_it->domain_id;
            hotspot.phase_id = demand.contract.demand_id;
            hotspot.time_window_ps = transfer_result.finish_time_ps - transfer_result.start_time_ps;
            hotspot.required_observation = "module_upgrade_candidate";
            report.fabric_hotspots.push_back(std::move(hotspot));
        }
        const auto cycle_link_count =
            std::count_if(request.topology.links.begin(), request.topology.links.end(),
                          [&](const Fabric::LinkSpec &link) {
                              return link.domain_id == domain_it->domain_id &&
                                     ((link.src_device == source_endpoint &&
                                       link.dst_device == destination_endpoint) ||
                                      (link.src_device == destination_endpoint &&
                                       link.dst_device == source_endpoint));
                          });
        if (module->fidelity_level() == Fabric::FidelityLevel::DES &&
            domain_it->domain_type == Fabric::FabricDomainKind::ScaleUp &&
            domain_it->member_devices.size() == 2 && cycle_link_count == 1 &&
            transfer_result.queue_delay_ps == 0 && transfer_result.congestion_delay_ps == 0 &&
            transfer_result.actual_path.size() == 2 && transfer.src_endpoints.size() == 1 &&
            transfer.dst_endpoints.size() == 1 &&
            transfer.src_endpoints.front() != transfer.dst_endpoints.front()) {
            CycleRefinementCandidate candidate;
            candidate.target_backend = "verilator-credit-link";
            candidate.domain_id = domain_it->domain_id;
            candidate.source_endpoint = transfer.src_endpoints.front();
            candidate.destination_endpoint = transfer.dst_endpoints.front();
            candidate.boundary = Fabric::make_credit_link_des_boundary(
                trace_identity, "attempt-0", transfer.phase_id, transfer.phase_id,
                transfer_result.start_time_ps, transfer.message_bytes, "", true, 0);
            std::size_t remaining_bytes = transfer.message_bytes;
            std::uint64_t message_id = 1;
            while (remaining_bytes != 0) {
                const std::size_t chunk =
                    std::min(remaining_bytes,
                             Fabric::kCreditLinkQueueDepthFlits * Fabric::kCreditLinkFlitBytes);
                candidate.messages.push_back(
                    {(message_id - 1) % Fabric::kCreditLinkVirtualChannels, message_id, chunk});
                remaining_bytes -= chunk;
                ++message_id;
            }
            report.cycle_refinement_candidates.push_back(std::move(candidate));
        }
        report.fabric_timeline.push_back(std::move(record));
        return contract_success();
    };

    std::map<std::string, uint64_t> node_completion_times_ps;
    std::map<std::string, uint64_t> call_completion_times_ps;
    std::map<std::string, const S2ExecutionNode *> nodes_by_id;
    std::map<std::string, std::string> call_ids_by_node;
    std::set<std::string> submitted_node_ids;
    std::set<std::string> completed_node_ids;
    std::set<std::string> kv_allocated_request_ids;
    std::set<std::string> submitted_handoff_ids;
    std::map<std::string, uint64_t> kv_resident_bytes_by_request;

    for (const auto &node : request.s2_trace.nodes) {
        if (node.node_id.empty() || !nodes_by_id.emplace(node.node_id, &node).second) {
            report.result = contract_fail_closed(
                ErrorCategory::ContractViolation, "RESOURCE_NODE_ID_INVALID",
                "S2 resource nodes require unique non-empty identifiers", node.node_id);
            return report;
        }
    }
    for (const auto &node : request.s2_trace.nodes) {
        for (const auto &dependency : node.dependencies) {
            if (nodes_by_id.find(dependency) == nodes_by_id.end()) {
                report.result = contract_fail_closed(
                    ErrorCategory::ContractViolation, "RESOURCE_NODE_DEPENDENCY_UNRESOLVED",
                    "S2 resource dependencies must reference a node in the same trace", dependency);
                return report;
            }
        }
    }

    struct ScheduledNetworkDemand {
        NetworkDemandRecord demand;
        std::string fragment_id;
        std::string source_node_id;
    };
    std::map<std::string, ScheduledNetworkDemand> scheduled_demands;
    std::set<std::string> seen_demand_ids;
    std::set<std::string> scheduled_node_ids;
    std::set<std::string> announced_node_completion_ids;
    std::set<std::string> deferred_node_completion_ids;
    std::set<std::string> committed_feedback_ids;
    const auto demand_ready_event_id = [](const std::string &demand_id) {
        return "resource-des::demand-ready::" + demand_id;
    };
    const auto demand_completion_event_id = [](const std::string &demand_id) {
        return "resource-des::demand-complete::" + demand_id;
    };
    const auto node_submit_event_id = [](const std::string &node_id) {
        return "resource-des::node-submit::" + node_id;
    };
    const auto node_completion_event_id = [](const std::string &node_id) {
        return "resource-des::node-complete::" + node_id;
    };

    const auto append_feedback = [&](const std::vector<ResourceFeedback> &feedback) {
        for (const auto &item : feedback) {
            ResourceFeedback normalized = item;
            if (!normalize_resource_feedback(normalized).succeeded() ||
                !committed_feedback_ids.insert(normalized.feedback_id).second) {
                report.result = contract_fail_closed(
                    ErrorCategory::ContractViolation, "RESOURCE_FEEDBACK_DUPLICATED",
                    "resource feedback must have a unique stable identity", item.subject_id);
                return;
            }
            // capacity_bytes == 0 asks this hosted path to provision enough backing state for
            // the submitted trace. Its derived high-water mark is not a modeled capacity limit
            // and therefore must not feed a synthetic pressure signal back into runtime policy.
            if (item.kind == ResourceFeedbackKind::KvPressureChanged &&
                !has_declared_physical_kv_capacity) {
                continue;
            }
            report.feedback.push_back(normalized);
            const auto trigger = runtime_trigger_from_resource_feedback(normalized);
            if (trigger.has_value()) {
                report.runtime_triggers.push_back(*trigger);
            }
            report.completion_time_ps = std::max(report.completion_time_ps, normalized.event_time_ps);
            if (normalized.kind == ResourceFeedbackKind::ModelExecutionCallCompleted) {
                call_completion_times_ps[normalized.model_execution_call_id] = normalized.event_time_ps;
            }
        }
    };

    const auto schedule_demands =
        [&](const std::vector<NetworkDemandRecord> &demands, const std::string &fragment_id,
            const std::string &source_node_id, const uint64_t current_time_ps,
            const std::string &causal_event_id, DesTransition &transition) -> ContractResult {
        for (const auto &demand : demands) {
            const std::string &demand_id = demand.contract.demand_id;
            if (demand_id.empty()) {
                return contract_fail_closed(
                    ErrorCategory::ContractViolation, "RESOURCE_DES_DEMAND_ID_MISSING",
                    "resource DES demands require a stable non-empty identity", source_node_id);
            }
            if (!seen_demand_ids.insert(demand_id).second ||
                !scheduled_demands
                     .emplace(demand_id,
                              ScheduledNetworkDemand{demand, fragment_id, source_node_id})
                     .second) {
                return contract_fail_closed(
                    ErrorCategory::ContractViolation, "RESOURCE_DES_DEMAND_ID_DUPLICATED",
                    "resource DES demand identities must be globally unique", demand_id);
            }
            const SimulationEventOrigin origin = demand.source_module == "kv_cache"
                                                     ? SimulationEventOrigin::KvCacheModel
                                                     : SimulationEventOrigin::CollectiveSemantics;
            transition.emitted_events.push_back(make_resource_des_event(
                origin, StableSimulationBoundary::CommunicationDemand,
                demand_ready_event_id(demand_id), demand_id, "resource_network_demand_ready",
                std::max(current_time_ps, demand.earliest_ready_time_ps), {causal_event_id}));
        }
        return contract_success();
    };

    const auto schedule_node_completion =
        [&](const S2ExecutionNode &node, const uint64_t completion_time_ps,
            const std::string &causal_event_id, DesTransition &transition) -> ContractResult {
        if (!announced_node_completion_ids.insert(node.node_id).second) {
            return contract_fail_closed(
                ErrorCategory::InternalFailure, "RESOURCE_DES_NODE_COMPLETION_DUPLICATED",
                "resource DES may announce each node completion only once", node.node_id);
        }
        transition.emitted_events.push_back(make_resource_des_event(
            SimulationEventOrigin::ExecutionSemantics, StableSimulationBoundary::ModelExecutionCall,
            node_completion_event_id(node.node_id), node.node_id, "resource_node_complete",
            completion_time_ps, {causal_event_id}));
        return contract_success();
    };

    const auto schedule_ready_nodes = [&](const uint64_t current_time_ps,
                                          const std::string &causal_event_id,
                                          DesTransition &transition) {
        size_t scheduled_count = 0;
        for (const auto &node : request.s2_trace.nodes) {
            if (scheduled_node_ids.find(node.node_id) != scheduled_node_ids.end() ||
                submitted_node_ids.find(node.node_id) != submitted_node_ids.end() ||
                completed_node_ids.find(node.node_id) != completed_node_ids.end()) {
                continue;
            }
            const bool dependencies_complete = std::all_of(
                node.dependencies.begin(), node.dependencies.end(),
                [&](const std::string &dependency) {
                    return completed_node_ids.find(dependency) != completed_node_ids.end();
                });
            if (!dependencies_complete) {
                continue;
            }
            uint64_t ready_time_ps = current_time_ps;
            const auto release_it = node_release_times_ps.find(node.node_id);
            if (release_it != node_release_times_ps.end()) {
                ready_time_ps = std::max(ready_time_ps, release_it->second);
            }
            std::vector<std::string> dependencies;
            dependencies.reserve(node.dependencies.size());
            for (const auto &dependency : node.dependencies) {
                dependencies.push_back(node_completion_event_id(dependency));
            }
            if (dependencies.empty()) {
                dependencies.push_back(causal_event_id);
            }
            transition.emitted_events.push_back(make_resource_des_event(
                SimulationEventOrigin::ExecutionSemantics,
                StableSimulationBoundary::ExecutionFragment, node_submit_event_id(node.node_id),
                node.node_id, "resource_node_submit", ready_time_ps, std::move(dependencies)));
            scheduled_node_ids.insert(node.node_id);
            ++scheduled_count;
        }
        return scheduled_count;
    };

    const auto finalize_node = [&](const S2ExecutionNode &node, const uint64_t current_time_ps,
                                   const std::string &causal_event_id,
                                   DesTransition &transition) -> ContractResult {
        if (completed_node_ids.find(node.node_id) != completed_node_ids.end()) {
            return contract_success();
        }
        const auto call_id_it = call_ids_by_node.find(node.node_id);
        if (call_id_it == call_ids_by_node.end()) {
            return contract_fail_closed(
                ErrorCategory::InternalFailure, "RESOURCE_CALL_ID_MISSING",
                "submitted resource node is missing its model-call identity", node.node_id);
        }
        const std::string &call_id = call_id_it->second;
        const auto completion_it = call_completion_times_ps.find(call_id);
        if (completion_it == call_completion_times_ps.end()) {
            return contract_fail_closed(
                ErrorCategory::InternalFailure, "RESOURCE_CALL_COMPLETION_MISSING",
                "resource lowering did not close the per-node model call", call_id);
        }
        // Device submission predicts a finish; state and KV release must wait for
        // that finish to commit on the global timeline, even if networking is faster.
        if (completion_it->second > current_time_ps) {
            if (deferred_node_completion_ids.insert(node.node_id).second) {
                transition.emitted_events.push_back(make_resource_des_event(
                    SimulationEventOrigin::DevicePerformanceModel,
                    StableSimulationBoundary::ResourceOperation,
                    "resource-des::resources-ready::" + node.node_id, node.node_id,
                    "resource_node_resources_ready", completion_it->second, {causal_event_id}));
            }
            return contract_success();
        }
        node_completion_times_ps[node.node_id] = completion_it->second;

        const auto completed_it = completed_request_ids_by_node.find(node.node_id);
        const bool preserve_for_pd_handoff =
            !node.disaggregation_group_id.empty() && node.kv_handoff_id.empty() &&
            pd_groups_with_handoff.find(node.disaggregation_group_id) !=
                pd_groups_with_handoff.end();
        if (completed_it != completed_request_ids_by_node.end() && !preserve_for_pd_handoff) {
            std::set<std::string> released_owner_ids;
            for (const auto &completed_request_id : completed_it->second) {
                const auto annotation_it = std::find_if(
                    node.collectives.begin(), node.collectives.end(), [&](const auto &annotation) {
                        return annotation_runtime_request_id(annotation) == completed_request_id;
                    });
                if (annotation_it == node.collectives.end()) {
                    return contract_fail_closed(
                        ErrorCategory::ContractViolation, "RESOURCE_COMPLETION_REQUEST_UNMAPPED",
                        "runtime completion must map to an S2 request annotation",
                        completed_request_id);
                }
                const size_t annotation_index =
                    static_cast<size_t>(std::distance(node.collectives.begin(), annotation_it));
                const std::string owner_id =
                    resource_request_id(trace_identity, node, *annotation_it, annotation_index);
                if (!released_owner_ids.insert(owner_id).second ||
                    kv_allocated_request_ids.find(owner_id) == kv_allocated_request_ids.end()) {
                    continue;
                }
                TileSim::Memory::KVCacheOperation release;
                release.operation_id =
                    node.node_id + "::kv_release_" + std::to_string(annotation_index);
                release.request_id = owner_id;
                release.fragment_id =
                    node.node_id + "::resource_" + std::to_string(annotation_index);
                release.model_execution_call_id = call_id;
                release.kind = TileSim::Memory::KVOperationKind::Release;
                release.event_time_ps = completion_it->second;
                const auto released = coordinator.apply_kv_cache_control(release);
                if (!released.succeeded()) {
                    append_feedback(released.feedback);
                    return released.result;
                }
                append_operations(released.operations);
                if (collect_detailed_evidence) {
                    report.network_demands.insert(report.network_demands.end(),
                                                  released.network_demands.begin(),
                                                  released.network_demands.end());
                }
                append_feedback(released.feedback);
                ContractResult scheduled =
                    schedule_demands(released.network_demands, release.fragment_id, node.node_id,
                                     current_time_ps, causal_event_id, transition);
                if (!scheduled.succeeded()) {
                    return scheduled;
                }
                kv_allocated_request_ids.erase(owner_id);
                kv_resident_bytes_by_request.erase(owner_id);
            }
        }
        completed_node_ids.insert(node.node_id);
        return schedule_node_completion(node, std::max(current_time_ps, completion_it->second),
                                        causal_event_id, transition);
    };

    const auto submit_node = [&](const S2ExecutionNode &node, const uint64_t current_time_ps,
                                 const std::string &causal_event_id,
                                 DesTransition &transition) -> ContractResult {
        const auto handoff_event_it = std::find_if(
            memory_evidence_trace.events.begin(), memory_evidence_trace.events.end(),
            [&](const S3MemoryTraceEvent &event) {
                return event.node_id == node.node_id && event.operation == "kv_handoff";
            });
        const bool submit_handoff =
            handoff_event_it != memory_evidence_trace.events.end() &&
            !handoff_event_it->handoff_id.empty() &&
            submitted_handoff_ids.insert(handoff_event_it->handoff_id).second;
        const std::string call_id = runtime_model_call_id(trace_identity, node);
        call_ids_by_node[node.node_id] = call_id;

        uint64_t node_resource_bytes = 0;
        for (const auto &annotation : node.collectives) {
            if (annotation.message_size_bytes >
                std::numeric_limits<uint64_t>::max() - node_resource_bytes) {
                return contract_fail_closed(
                    ErrorCategory::InvalidInput, "RESOURCE_NODE_BYTES_OVERFLOW",
                    "batched S2 resource demand exceeds uint64 accounting range", node.node_id);
            }
            node_resource_bytes += annotation.message_size_bytes;
        }
        uint64_t node_ready_time_ps = current_time_ps;
        const auto release_it = node_release_times_ps.find(node.node_id);
        if (release_it != node_release_times_ps.end()) {
            node_ready_time_ps = std::max(node_ready_time_ps, release_it->second);
        }
        for (const auto &dependency : node.dependencies) {
            node_ready_time_ps =
                std::max(node_ready_time_ps, node_completion_times_ps.at(dependency));
        }
        const uint64_t expected_fragment_count = static_cast<uint64_t>(node.collectives.size());
        if (expected_fragment_count == 0) {
            submitted_node_ids.insert(node.node_id);
            node_completion_times_ps[node.node_id] = node_ready_time_ps;
            completed_node_ids.insert(node.node_id);
            return schedule_node_completion(node, node_ready_time_ps, causal_event_id, transition);
        }

        for (size_t index = 0; index < node.collectives.size(); ++index) {
            const auto &annotation = node.collectives[index];
            const bool local_device =
                annotation.tp_degree == 1 && annotation.participants.size() == 1;
            const std::string owner_id =
                resource_request_id(trace_identity, node, annotation, index);
            TileSim::Execution::ExecutionFragment fragment;
            fragment.fragment_id = node.node_id + "::resource_" + std::to_string(index);
            fragment.request_id = owner_id;
            fragment.model_execution_call_id = call_id;
            fragment.batch_id = node.runtime_batch_id;
            fragment.iteration_id = node.runtime_iteration_id;
            fragment.partition_reference = node.node_id;
            fragment.local_partition_id = node.node_id;
            fragment.operation_kind = node.op_type.empty() ? node.execution_phase : node.op_type;
            fragment.completion_condition = "all_resources_completed";
            FragmentResourceIntent intent;
            intent.fragment = fragment;
            intent.event_time_ps = node_ready_time_ps;
            intent.expected_fragment_count_for_call = expected_fragment_count;
            if (index == 0 && node_resource_bytes > 0) {
                TileSim::S4::DeviceResourceTask task;
                task.task_id = fragment.fragment_id + "_device";
                task.request_id = owner_id;
                task.fragment_id = fragment.fragment_id;
                task.model_execution_call_id = call_id;
                task.kind = TileSim::S4::DeviceTaskKind::Memory;
                task.operation_kind = fragment.operation_kind;
                task.memory_bytes = node_resource_bytes;
                task.placement_id = resolve_device_placement(node, annotation);
                task.stream_id =
                    node.execution_group_id.empty() ? "default" : node.execution_group_id;
                device_scope_by_fragment[fragment.fragment_id] =
                    annotation.tp_degree > 1 || annotation.participants.size() > 1
                        ? "homogeneous_tp_rank_representative"
                        : "explicit_placement";
                auto &placements = device_placements_by_fragment[fragment.fragment_id];
                placements = resolve_device_placements(node, annotation);
                if (placements.empty() && !task.placement_id.empty())
                    placements.push_back(task.placement_id);
                intent.device_task = std::move(task);
            }
            if (annotation.message_size_bytes > 0) {
                TileSim::Memory::KVCacheOperation kv;
                kv.operation_id = fragment.fragment_id + "_kv";
                kv.request_id = owner_id;
                kv.fragment_id = fragment.fragment_id;
                kv.model_execution_call_id = call_id;
                const bool kv_allocated =
                    kv_allocated_request_ids.find(owner_id) != kv_allocated_request_ids.end();
                if (submit_handoff && index == 0) {
                    kv.kind = TileSim::Memory::KVOperationKind::Migrate;
                    kv.bytes = kv_resident_bytes_by_request[owner_id];
                    kv.source_pool = handoff_event_it->source_placement_group_id;
                    kv.destination_pool = handoff_event_it->destination_placement_group_id;
                } else {
                    kv.kind = kv_allocated ? TileSim::Memory::KVOperationKind::Grow
                                           : TileSim::Memory::KVOperationKind::Allocate;
                    kv.bytes = annotation.message_size_bytes;
                    kv.destination_pool =
                        node.placement_group_id.empty() ? "shared_pool" : node.placement_group_id;
                }
                if (!(submit_handoff && index == 0)) {
                    if (kv_resident_bytes_by_request[owner_id] >
                        std::numeric_limits<uint64_t>::max() - kv.bytes) {
                        return contract_fail_closed(
                            ErrorCategory::InvalidInput, "RESOURCE_KV_RESIDENCY_OVERFLOW",
                            "per-request KV residency exceeds uint64 accounting range", owner_id);
                    }
                    kv_resident_bytes_by_request[owner_id] += kv.bytes;
                }
                kv.content_key = owner_id;
                intent.kv_operation = std::move(kv);
                kv_allocated_request_ids.insert(owner_id);
            }

            if (!local_device) {
                TileSim::Collective::CollectiveOperation collective;
                collective.collective_id =
                    annotation.collective_id.empty()
                        ? fragment.fragment_id + "_collective"
                        : annotation.collective_id + "::" + fragment.fragment_id;
                collective.request_id = owner_id;
                collective.fragment_id = fragment.fragment_id;
                collective.model_execution_call_id = call_id;
                collective.collective_type = annotation.collective_type;
                std::transform(collective.collective_type.begin(), collective.collective_type.end(),
                               collective.collective_type.begin(), [](const unsigned char value) {
                                   return static_cast<char>(std::tolower(value));
                               });
                collective.algorithm = TileSim::Collective::CollectiveAlgorithm::Ring;
                collective.participants = annotation.participants;
                collective.message_bytes = annotation.message_size_bytes;
                Fabric::select_whole_group(request.topology, collective);
                intent.collective_operation = std::move(collective);
            }

            const auto submitted = coordinator.submit_resource_intent(intent);
            if (!submitted.succeeded()) {
                append_feedback(submitted.feedback);
                return submitted.result;
            }
            append_operations(submitted.operations);
            if (collect_detailed_evidence) {
                report.network_demands.insert(report.network_demands.end(),
                                              submitted.network_demands.begin(),
                                              submitted.network_demands.end());
            }
            append_feedback(submitted.feedback);
            ContractResult scheduled =
                schedule_demands(submitted.network_demands, fragment.fragment_id, node.node_id,
                                 current_time_ps, causal_event_id, transition);
            if (!scheduled.succeeded()) {
                return scheduled;
            }
        }
        submitted_node_ids.insert(node.node_id);
        if (call_completion_times_ps.find(call_id) != call_completion_times_ps.end()) {
            return finalize_node(node, current_time_ps, causal_event_id, transition);
        }
        return contract_success();
    };

    SimulationEventIngressBatch initial_events;
    initial_events.records.push_back(make_resource_des_event(
        SimulationEventOrigin::ExecutionSemantics, StableSimulationBoundary::ExecutionFragment,
        "resource-des::bootstrap::" + trace_identity, trace_identity, "resource_des_bootstrap", 0));

    DesRunConfiguration des_configuration;
    des_configuration.run_id = "resource-des::" + trace_identity;
    des_configuration.attempt_id = "attempt-0";
    des_configuration.configuration_digest =
        "resource-des-v1::" + trace_identity +
        "::nodes=" + std::to_string(request.s2_trace.nodes.size()) +
        "::fragments=" + std::to_string(fragment_count) +
        "::domains=" + std::to_string(request.topology.domains.size());
    const ResourceDesEventBudget des_event_budget =
        derive_resource_des_event_budget(request.s2_trace);
    des_configuration.max_committed_events = des_event_budget.max_committed_events;
    des_configuration.max_same_time_commits = des_event_budget.max_same_time_commits;

    ContractResult transition_error = contract_success();
    const auto classify_failure = [](const ContractResult &result) {
        for (const auto &error : result.errors) {
            if (error.code.find("BACKEND") != std::string::npos ||
                error.code.find("EXTERNAL") != std::string::npos) {
                return DesFailureKind::ExternalBackendFailure;
            }
            if (error.code.find("CONGESTION") != std::string::npos) {
                return DesFailureKind::CongestionInstability;
            }
        }
        return DesFailureKind::ModelStall;
    };
    const auto reject_transition = [&](DesTransition &transition, const ContractResult &error) {
        transition_error = error;
        transition.result = error;
        transition.failure_kind = classify_failure(error);
    };

    const DesRunResult des_result = DeterministicDesKernel().run(
        des_configuration, initial_events,
        [&](const SimulationEventIngressRecord &current, const uint64_t) {
            DesTransition transition;
            const std::string &event_kind = current.event.event_kind;
            const std::string &subject_id = current.event.subject_id;
            const uint64_t event_time_ps = current.event.event_time_ps;

            if (event_kind == "resource_des_bootstrap") {
                const size_t scheduled =
                    schedule_ready_nodes(event_time_ps, current.event.event_id, transition);
                if (scheduled == 0 && !request.s2_trace.nodes.empty()) {
                    reject_transition(
                        transition,
                        contract_fail_closed(
                            ErrorCategory::ContractViolation, "RESOURCE_NODE_DEPENDENCY_CYCLE",
                            "S2 resource dependencies must form an executable acyclic graph",
                            request.s2_trace.trace_name));
                }
                return transition;
            }

            if (event_kind == "resource_node_submit") {
                const auto node_it = nodes_by_id.find(subject_id);
                if (node_it == nodes_by_id.end()) {
                    reject_transition(
                        transition,
                        contract_fail_closed(
                            ErrorCategory::ContractViolation, "RESOURCE_DES_NODE_MISSING",
                            "resource DES node event must reference a loaded S2 node", subject_id));
                    return transition;
                }
                const ContractResult submitted = submit_node(*node_it->second, event_time_ps,
                                                             current.event.event_id, transition);
                if (!submitted.succeeded()) {
                    reject_transition(transition, submitted);
                }
                return transition;
            }

            if (event_kind == "resource_node_resources_ready") {
                const auto result = finalize_node(*nodes_by_id.at(subject_id), event_time_ps,
                                                  current.event.event_id, transition);
                if (!result.succeeded()) reject_transition(transition, result);
                return transition;
            }

            if (event_kind == "resource_node_complete") {
                if (completed_node_ids.find(subject_id) == completed_node_ids.end()) {
                    reject_transition(
                        transition,
                        contract_fail_closed(
                            ErrorCategory::InternalFailure, "RESOURCE_DES_NODE_NOT_COMPLETED",
                            "resource DES completion event requires committed node state",
                            subject_id));
                    return transition;
                }
                schedule_ready_nodes(event_time_ps, current.event.event_id, transition);
                return transition;
            }

            if (event_kind == "resource_network_demand_ready") {
                const auto scheduled_it = scheduled_demands.find(subject_id);
                if (scheduled_it == scheduled_demands.end()) {
                    reject_transition(
                        transition,
                        contract_fail_closed(
                            ErrorCategory::InternalFailure, "RESOURCE_DES_DEMAND_MISSING",
                            "resource DES demand-ready event requires active demand state",
                            subject_id));
                    return transition;
                }
                uint64_t completion_time_ps = 0;
                const ScheduledNetworkDemand &scheduled = scheduled_it->second;
                const ContractResult fabric_result =
                    execute_fabric_demand(scheduled.demand, scheduled.fragment_id,
                                          scheduled.source_node_id, event_time_ps, completion_time_ps);
                if (!fabric_result.succeeded()) {
                    reject_transition(transition, fabric_result);
                    return transition;
                }
                transition.emitted_events.push_back(make_resource_des_event(
                    SimulationEventOrigin::NetworkHardwareResources,
                    StableSimulationBoundary::CommunicationDemand,
                    demand_completion_event_id(subject_id), subject_id,
                    "resource_network_demand_complete", std::max(event_time_ps, completion_time_ps),
                    {current.event.event_id}));
                return transition;
            }

            if (event_kind == "resource_network_demand_complete") {
                const auto scheduled_it = scheduled_demands.find(subject_id);
                if (scheduled_it == scheduled_demands.end()) {
                    reject_transition(
                        transition,
                        contract_fail_closed(
                            ErrorCategory::InternalFailure, "RESOURCE_DES_COMPLETION_UNROUTED",
                            "resource DES completion requires active demand routing", subject_id));
                    return transition;
                }
                const ScheduledNetworkDemand scheduled = scheduled_it->second;
                const auto completed =
                    coordinator.complete_resource_network_demand(subject_id, event_time_ps);
                if (!completed.succeeded()) {
                    append_feedback(completed.feedback);
                    reject_transition(transition, completed.result);
                    return transition;
                }
                append_operations(completed.operations);
                if (collect_detailed_evidence) {
                    report.network_demands.insert(report.network_demands.end(),
                                                  completed.network_demands.begin(),
                                                  completed.network_demands.end());
                }
                append_feedback(completed.feedback);
                scheduled_demands.erase(scheduled_it);
                const ContractResult scheduled_result = schedule_demands(
                    completed.network_demands, scheduled.fragment_id, scheduled.source_node_id,
                    event_time_ps, current.event.event_id, transition);
                if (!scheduled_result.succeeded()) {
                    reject_transition(transition, scheduled_result);
                    return transition;
                }

                const auto call_id_it = call_ids_by_node.find(scheduled.source_node_id);
                if (call_id_it != call_ids_by_node.end() &&
                    call_completion_times_ps.find(call_id_it->second) !=
                        call_completion_times_ps.end()) {
                    const ContractResult finalized =
                        finalize_node(*nodes_by_id.at(scheduled.source_node_id), event_time_ps,
                                      current.event.event_id, transition);
                    if (!finalized.succeeded()) {
                        reject_transition(transition, finalized);
                    }
                }
                return transition;
            }

            reject_transition(
                transition, contract_fail_closed(ErrorCategory::ContractViolation,
                                                 "RESOURCE_DES_EVENT_KIND_UNSUPPORTED",
                                                 "resource DES received an unsupported event kind",
                                                 event_kind));
            return transition;
        });

    report.scheduling_path = "deterministic_des_kernel";
    report.des_termination = to_string(des_result.termination);
    report.des_committed_event_digest = des_result.committed_event_digest;
    report.des_committed_event_count = static_cast<uint64_t>(des_result.committed_events.size());
    report.des_max_committed_events = static_cast<uint64_t>(des_configuration.max_committed_events);
    report.des_max_same_time_commits =
        static_cast<uint64_t>(des_configuration.max_same_time_commits);
    if (collect_detailed_evidence) {
        report.des_committed_events = des_result.committed_events;
    }
    if (!des_result.result.succeeded()) {
        report.cycle_refinement_candidates.clear();
        report.result = transition_error.succeeded() ? des_result.result : transition_error;
        return report;
    }
    for (auto &candidate : report.cycle_refinement_candidates) {
        candidate.boundary.des_committed_event_digest = report.des_committed_event_digest;
    }
    if (completed_node_ids.size() != request.s2_trace.nodes.size() && scheduled_demands.empty()) {
        report.des_termination = to_string(DesTermination::DependencyDeadlock);
        report.result =
            contract_fail_closed(ErrorCategory::ContractViolation, "RESOURCE_NODE_DEPENDENCY_CYCLE",
                                 "S2 resource dependencies must form an executable acyclic graph",
                                 request.s2_trace.trace_name);
        return report;
    }
    if (completed_node_ids.size() != request.s2_trace.nodes.size() || !scheduled_demands.empty()) {
        report.result = contract_fail_closed(
            ErrorCategory::ContractViolation, "RESOURCE_DES_EXECUTION_INCOMPLETE",
            "resource DES completed with unresolved nodes or network demands",
            request.s2_trace.trace_name);
        return report;
    }
    if (collect_detailed_evidence) {
        for (const auto &[domain_id, module] : fabric_modules) {
            report.fabric_module_stats[domain_id] = module->collect_stats();
        }
    }
    // Preserve the actual S5 plan and its live step state for the canonical
    // execution-replay artifact.  This is a snapshot of the coordinator that
    // executed the DES resource timeline; do not reconstruct it from metrics
    // or from the input topology at the export boundary.
    if (collect_detailed_evidence) {
        report.collective_plans = coordinator.collective_.plans();
    }
    report.invariant_report = coordinator.check_resource_invariants();
    report.result = report.invariant_report.result;
    return report;
}

ResourceInvariantReport S7Host::check_resource_invariants() const noexcept {
    auto kv_report = kv_cache_.check_invariants();
    if (!kv_report.succeeded()) {
        return kv_report;
    }
    auto device_report = device_.check_invariants(true);
    if (!device_report.succeeded()) {
        return device_report;
    }
    for (const auto &[placement, device] : placed_devices_) {
        (void)placement;
        auto placed_report = device.check_invariants(true);
        if (!placed_report.succeeded())
            return placed_report;
        device_report.owned_object_count += placed_report.owned_object_count;
    }
    auto collective_report = collective_.check_invariants();
    if (!collective_report.succeeded()) {
        return collective_report;
    }
    ResourceInvariantReport report;
    for (const auto &[call_id, call] : resource_calls_) {
        (void)call_id;
        if (call.expected_fragment_count == 0 ||
            call.fragment_ids.size() > call.expected_fragment_count) {
            report.result = contract_fail_closed(
                ErrorCategory::ContractViolation, "RESOURCE_CALL_PROGRESS_INVARIANT_FAILED",
                "model-call fragment accounting must remain bounded", call_id);
            return report;
        }
    }
    for (const auto &[fragment_id, fragment] : resource_fragments_) {
        for (const std::string &dependency_id : fragment.dependency_fragment_ids) {
            const auto dependency_it = resource_fragments_.find(dependency_id);
            if (dependency_it == resource_fragments_.end() ||
                dependency_it->second.request_id != fragment.request_id ||
                dependency_it->second.model_execution_call_id != fragment.model_execution_call_id ||
                dependency_it->second.kv_pending ||
                dependency_it->second.deferred_collective_operation.has_value() ||
                dependency_it->second.collective_pending ||
                dependency_it->second.completion_time_ps > fragment.completion_time_ps) {
                report.result = contract_fail_closed(
                    ErrorCategory::ContractViolation,
                    "RESOURCE_FRAGMENT_DEPENDENCY_INVARIANT_FAILED",
                    "resource dependencies must resolve within scope before dependent execution",
                    fragment_id);
                return report;
            }
        }
    }
    for (const auto &[demand_id, route] : resource_demand_routes_) {
        (void)demand_id;
        if (resource_fragments_.find(route.second) == resource_fragments_.end()) {
            report.result = contract_fail_closed(
                ErrorCategory::ContractViolation, "RESOURCE_DEMAND_ROUTE_INVARIANT_FAILED",
                "network demand routes must resolve to owned fragments", demand_id);
            return report;
        }
    }
    report.owned_object_count = kv_report.owned_object_count + device_report.owned_object_count +
                                collective_report.owned_object_count + resource_fragments_.size();
    report.live_bytes = kv_report.live_bytes;
    report.emitted_network_bytes =
        kv_report.emitted_network_bytes + collective_report.emitted_network_bytes;
    report.result = contract_success();
    return report;
}

std::string S7Host::save_resource_kv_state() const {auto state=kv_cache_;DenseArchive::Archive a;a(state);return a.bytes;}
void S7Host::load_resource_kv_state(const std::string &bytes) {
    if(kv_cache_.used_bytes()||!resource_fragments_.empty()||!resource_calls_.empty()||!resource_demand_routes_.empty()||!placed_devices_.empty()||!device_.executions().empty())throw std::runtime_error("KV_BOUNDARY_IMPORT_REQUIRES_IDLE_OWNER");
    auto state=Memory::KVCacheStateMachine(kv_config_);DenseArchive::Archive a(bytes);a(state);a.finish();
    const auto checked=state.check_invariants();if(!checked.succeeded())throw std::runtime_error(checked.result.errors.front().code);
    kv_cache_=std::move(state);
}
ContractResult S7Host::commit_resource_kv_write(const std::string &owner,const std::string &content,const std::string &pool,uint64_t bytes,uint64_t time) {return kv_cache_.commit_local_write(owner,content,pool,bytes,time);}
ContractResult S7Host::validate_resource_kv_read(const std::string &owner,const std::string &content,const std::string &pool,uint64_t bytes,uint64_t time,bool exact_prefix) const {return kv_cache_.validate_local_read(owner,content,pool,bytes,time,exact_prefix);}

void S7Host::validate_device_snapshot(const std::vector<ResourceOperationRecord>& operations,
                                     const std::map<std::string,S4::DeviceResourceTask>& tasks) const {
    std::map<std::string,std::vector<S4::DeviceTaskExecution>> expected;
    std::map<std::string,std::string> streams;std::set<std::string> seen;
    for(const auto& op:operations)if(op.contract.resource_kind=="device"){
        const auto it=tasks.find(op.contract.operation_id);
        if(it==tasks.end() || !seen.insert(it->first).second)throw std::runtime_error("TILELANG_JOINT_DEVICE_TASK_MISSING");
        const auto& t=it->second;const auto& a=op.attributes;
        if (!t.source_program_sha256.empty()) {
            // Archived attribution is evidence, not an authority for the resumed
            // run. Bind it to the task reconstructed from the frozen input.
            std::map<std::string,std::string> identity{
                {"source_program_sha256",t.source_program_sha256},
                {"source_kernel_sha256",t.source_kernel_sha256},
                {"source_operation_id",t.source_operation_id},
                {"source_operation_kind",t.source_operation_kind},
                {"source_selection_id",t.source_selection_id},
                {"source_operator_instance",t.source_operator_instance},
                {"declared_service_ps",std::to_string(t.declared_service_ps)}};
            if (!t.source_cost_profile_id.empty()) {
                identity.insert({{"source_cost_profile_id",t.source_cost_profile_id},
                    {"calibration_asset_id",t.source_cost_asset_id},
                    {"calibration_asset_sha256",t.source_cost_asset_sha256},
                    {"profile_source_id",t.source_cost_source_id},
                    {"source_cost_physical_run_id",t.source_cost_run_id},
                    {"profile_generation_path",t.source_cost_generation_method},
                    {"source_cost_service_origin",t.source_cost_service_origin},
                    {"source_cost_observed_fields",t.source_cost_service_origin=="observed"?"[\"service_ps\"]":"[]"},
                    {"source_cost_inferred_fields",t.source_cost_service_origin=="inferred"?"[\"service_ps\"]":"[]"},
                    {"profile_source_mode",t.source_cost_source_mode},
                    {"profile_claim_scope",t.source_cost_source_mode=="real_trace" ? "awaiting_calibration" : "synthetic_consistency"},
                    {"profile_calibration_level","uncalibrated"}});
            }
            for (const auto& [key,value]:identity) {
                const auto saved=a.find(key);
                if (saved==a.end() || saved->second!=value)
                    throw std::runtime_error("TILELANG_JOINT_SOURCE_PROVENANCE_MISMATCH");
            }
            if (t.source_cost_profile_id.empty() && a.count("source_cost_profile_id"))
                throw std::runtime_error("TILELANG_JOINT_SOURCE_PROVENANCE_MISMATCH");
        }
        if(op.start_time_ps<t.ready_time_ps || t.kind==S4::DeviceTaskKind::Copy)throw std::runtime_error("TILELANG_JOINT_DEVICE_TASK_UNSUPPORTED");
        expected[t.placement_id].push_back({t.task_id,a.at("resource_lane"),t.ready_time_ps,op.start_time_ps,op.completion_time_ps,
            op.start_time_ps-t.ready_time_ps,std::stoull(a.at("compute_service_ps")),std::stoull(a.at("memory_service_ps")),0});
        streams[t.task_id]=t.stream_id;
    }
    device_.validate_snapshot_executions(expected[""],streams);
    for(const auto& [id,owner]:placed_devices_)owner.validate_snapshot_executions(expected[id],streams);
    for(const auto& [id,items]:expected)if(!items.empty() && !id.empty() && !placed_devices_.count(id))throw std::runtime_error("TILELANG_JOINT_DEVICE_OWNER_MISSING");
}

std::string S7Host::resource_boundary_state_json() const {
    const auto quote=[](const auto &value){return "\""+escape_json_string(value)+"\"";};
    std::ostringstream out;
    out << "{\"global_time_ps\":" << resource_global_time_ps_ << ",\"kv_used_bytes\":" << kv_cache_.used_bytes() << ",\"pages\":[";
    bool first=true;
    for (const auto &[id,p]:kv_cache_.pages()) {
        if (!first) out << ',';
        first=false;
        out << "{\"id\":" << quote(id) << ",\"content\":" << quote(p.content_key) << ",\"pool\":" << quote(p.residency_pool)
            << ",\"owner_rank\":" << quote(p.owner_rank) << ",\"residency_rank\":" << quote(p.residency_rank)
            << ",\"device_id\":" << quote(p.device_id) << ",\"device_profile_id\":" << quote(p.device_profile_id)
            << ",\"offset\":" << p.content_offset_bytes << ",\"valid_bytes\":" << p.valid_bytes << ",\"ready_ps\":" << p.ready_time_ps
            << ",\"allocated_ps\":" << p.allocated_time_ps << ",\"last_access\":" << p.last_access_sequence << ",\"references\":" << p.reference_count
            << ",\"direct_visible\":" << (p.direct_content_visible?"true":"false") << '}';
    }
    out << "],\"published_prefixes\":" << kv_cache_.published_prefix_count() << ",\"published_prefix_pages\":" << kv_cache_.published_prefix_page_count()
        << ",\"device\":" << device_.boundary_state_json() << ",\"placed_devices\":{";
    first=true;for (const auto &[id,device]:placed_devices_) { if (!first) out << ',';first=false;out << quote(id) << ':' << device.boundary_state_json(); }
    out << "},\"fragments\":[";first=true;
    for (const auto &[id,f]:resource_fragments_) { if (!first) out << ',';first=false;out << "{\"id\":" << quote(id) << ",\"finish_ps\":" << f.completion_time_ps << ",\"kv_pending\":" << (f.kv_pending?"true":"false") << ",\"collective_pending\":" << (f.collective_pending?"true":"false") << ",\"device_deferred\":" << (f.deferred_device_task?"true":"false") << '}'; }
    out << "],\"demand_routes\":[";first=true;
    for (const auto &[id,route]:resource_demand_routes_) { if (!first) out << ',';first=false;out << "{\"id\":" << quote(id) << ",\"fragment\":" << quote(route.second) << ",\"ready_ps\":" << resource_demand_ready_times_ps_.at(id) << '}'; }
    out << "]}";return out.str();
}

std::optional<TileSim::Runtime::RuntimeTrigger>
S7Host::runtime_trigger_from_resource_feedback(const ResourceFeedback &feedback) {
    if (feedback.kind == ResourceFeedbackKind::PdHandoffReady) {
        return TileSim::Runtime::RuntimeTrigger(
            TileSim::Runtime::RuntimeTriggerKind::KvHandoffCompleted, feedback.event_time_ps,
            {}, feedback.subject_id, false, {feedback.request_id}, feedback.feedback_id,
            feedback.feedback_domain);
    }
    if (feedback.kind == ResourceFeedbackKind::KvPressureChanged) {
        return TileSim::Runtime::RuntimeTrigger(TileSim::Runtime::RuntimeTriggerKind::KvPressure,
                                                feedback.event_time_ps, {}, "",
                                                feedback.pressure_active, feedback.request_id.empty()
                                                    ? std::vector<std::string>{}
                                                    : std::vector<std::string>{feedback.request_id},
                                                feedback.feedback_id, feedback.feedback_domain);
    }
    if (feedback.kind == ResourceFeedbackKind::NetworkBackpressureChanged) {
        const std::string source = feedback.network_demand_id.empty()
                                       ? feedback.feedback_id
                                       : feedback.network_demand_id;
        return TileSim::Runtime::RuntimeTrigger(
            TileSim::Runtime::RuntimeTriggerKind::NetworkFeedback, feedback.event_time_ps, {}, "",
            feedback.pressure_active,
            feedback.request_id.empty() ? std::vector<std::string>{}
                                        : std::vector<std::string>{feedback.request_id},
            source, feedback.feedback_domain);
    }
    if (feedback.kind == ResourceFeedbackKind::ModelExecutionCallCompleted) {
        return TileSim::Runtime::RuntimeTrigger(
            TileSim::Runtime::RuntimeTriggerKind::ModelExecutionCompleted, feedback.event_time_ps,
            {}, feedback.model_execution_call_id, false, {}, feedback.feedback_id,
            feedback.feedback_domain);
    }
    return std::nullopt;
}

} // namespace Core
} // namespace TileSim
