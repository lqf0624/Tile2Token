#include "S1_Runtime/EngineSemanticProfile.h"

#include <algorithm>
#include <unordered_set>

namespace TileSim {
namespace Runtime {

namespace {

EngineSemanticProfile vllm_profile() {
    EngineSemanticProfile profile;
    profile.engine_type = "vllm";
    profile.semantic_version = "vllm.0.6.semantic.v1";
    profile.scheduler_kind = EngineSchedulerKind::DecodeFirst;
    profile.decision_triggers = {"request_arrival",      "model_execution_completed",
                                 "kv_pressure",          "network_feedback",
                                 "kv_offload_completed", "kv_restore_completed"};
    profile.owned_state = {TileSim::Core::TargetStateDomain::RequestQueue,
                           TileSim::Core::TargetStateDomain::LogicalCachePolicy};
    profile.ordered_decisions = {"admit_requests",
                                 "apply_logical_cache_policy",
                                 "select_decode_requests",
                                 "select_prefill_requests",
                                 "form_continuous_batch",
                                 "select_lower_priority_decode_victims",
                                 "defer_admission_until_victim_batch_offloaded",
                                 "wait_for_physical_kv_restore_before_decode",
                                 "emit_model_execution_calls"};
    profile.tie_breaking_rules = {"priority_descending", "decode_before_prefill",
                                  "arrival_time_ascending", "request_id_ascending"};
    profile.cache_interactions = {"logical_prefix_lookup", "logical_block_allocation_intent",
                                  "preemption_recompute_intent", "exclusive_kv_offload_intent",
                                  "exclusive_kv_restore_intent"};
    profile.output_contracts = {"engine_decision", "model_execution_call", "logical_cache_intent"};
    profile.supported_features = {"continuous_batching", "chunked_prefill", "prefix_cache",
                                  "preemption_recompute", "preemption_swap"};
    profile.unsupported_features = {"speculative_decode", "pipeline_parallel_async"};
    return profile;
}

EngineSemanticProfile vllm_budget_profile(bool mixed) {
    auto profile = vllm_profile();
    profile.semantic_version = mixed ? "vllm.v1.mixed_batch.v1" : "vllm.0.5.prefill_budget.v1";
    profile.scheduler_kind = mixed ? EngineSchedulerKind::JointDecodePrefill
                                   : EngineSchedulerKind::PrefillFirst;
    profile.decision_triggers = {"request_arrival", "model_execution_completed",
                                 "network_feedback"};
    profile.ordered_decisions = {
        "admit_requests", mixed ? "select_decode_then_prefill" : "select_prefill_before_decode",
        "charge_iteration_token_budget", "emit_model_execution_calls"};
    profile.tie_breaking_rules = {mixed ? "decode_before_prefill" : "prefill_before_decode",
                                  "priority_descending", "arrival_time_ascending",
                                  "request_id_ascending"};
    profile.cache_interactions = {"logical_block_allocation_intent"};
    profile.supported_features = {"continuous_batching", "iteration_token_budget"};
    if (mixed) {
        profile.supported_features.push_back("chunked_prefill");
        profile.supported_features.push_back("mixed_batching");
    } else {
        profile.unsupported_features.push_back("chunked_prefill");
    }
    profile.unsupported_features.insert(profile.unsupported_features.end(),
        {"native_engine_equivalence", "prefix_cache", "preemption_recompute",
         "preemption_swap", "disaggregated_serving"});
    return profile;
}

// A TileSim intervention for non-chunked execution. Keep the original
// Decode-first profile intact, including its replay contract.
EngineSemanticProfile fair_prefill_profile() {
    auto profile = vllm_budget_profile(false);
    profile.semantic_version = "vllm.0.6.tilesim_fair.v1";
    profile.ordered_decisions[1] = "select_prefill_unless_decode_already_waited_one_prefill";
    profile.tie_breaking_rules[0] = "bounded_prefill_priority";
    return profile;
}

EngineSemanticProfile vllm_pd_profile() {
    auto profile = vllm_profile();
    profile.semantic_version = "vllm.0.6.tilesim_pd.v1";
    profile.decision_triggers.push_back("kv_handoff_completed");
    profile.ordered_decisions.push_back("wait_for_physical_kv_before_decode");
    profile.cache_interactions.push_back("exclusive_physical_kv_migration");
    profile.supported_features = {"continuous_batching", "chunked_prefill",
                                  "disaggregated_serving"};
    profile.unsupported_features.insert(
        profile.unsupported_features.end(),
        {"prefix_cache", "preemption_recompute", "heterogeneous_pd", "multi_rank_pd"});
    return profile;
}

EngineSemanticProfile sglang_profile() {
    EngineSemanticProfile profile;
    profile.engine_type = "sglang";
    profile.semantic_version = "sglang.0.4.semantic.v1";
    profile.scheduler_kind = EngineSchedulerKind::PrefixReuseFirst;
    profile.decision_triggers = {"request_arrival", "iteration_complete", "radix_cache_update",
                                 "network_feedback"};
    profile.owned_state = {TileSim::Core::TargetStateDomain::RequestQueue,
                           TileSim::Core::TargetStateDomain::LogicalCachePolicy};
    profile.ordered_decisions = {"admit_requests", "lookup_radix_prefix", "rank_by_prefix_reuse",
                                 "form_continuous_batch", "emit_model_execution_calls"};
    profile.tie_breaking_rules = {"prefix_reuse_descending", "priority_descending",
                                  "arrival_time_ascending", "request_id_ascending"};
    profile.cache_interactions = {"logical_radix_lookup", "logical_prefix_reuse_intent",
                                  "logical_eviction_intent"};
    profile.output_contracts = {"engine_decision", "model_execution_call", "logical_cache_intent"};
    profile.supported_features = {"continuous_batching", "chunked_prefill", "radix_prefix_cache",
                                  "prefix_aware_scheduling"};
    profile.unsupported_features = {"speculative_decode", "hierarchical_cache_controller"};
    return profile;
}

EngineSemanticProfile tensorrt_llm_profile() {
    EngineSemanticProfile profile;
    profile.engine_type = "tensorrt_llm";
    profile.semantic_version = "tensorrt_llm.0.12.semantic.v1";
    profile.scheduler_kind = EngineSchedulerKind::InflightCapacityFirst;
    profile.decision_triggers = {"request_arrival", "iteration_boundary", "capacity_update",
                                 "network_feedback"};
    profile.owned_state = {TileSim::Core::TargetStateDomain::RequestQueue,
                           TileSim::Core::TargetStateDomain::LogicalCachePolicy};
    profile.ordered_decisions = {"admit_by_capacity", "apply_logical_paged_kv_policy",
                                 "rank_inflight_requests", "form_inflight_batch",
                                 "emit_model_execution_calls"};
    profile.tie_breaking_rules = {"admitted_inflight_first", "priority_descending",
                                  "arrival_time_ascending", "request_id_ascending"};
    profile.cache_interactions = {"logical_paged_kv_lookup", "logical_page_allocation_intent",
                                  "logical_capacity_release_intent"};
    profile.output_contracts = {"engine_decision", "model_execution_call", "logical_cache_intent"};
    profile.supported_features = {"inflight_batching", "paged_kv_cache",
                                  "capacity_aware_scheduling"};
    profile.unsupported_features = {"speculative_decode", "disaggregated_serving"};
    return profile;
}

EngineSemanticProfile parallel_profile(EngineSemanticProfile profile,const std::string& version) {
    profile.semantic_version=version;
    profile.decision_triggers.push_back("parallel_dispatch");
    profile.ordered_decisions.insert(profile.ordered_decisions.begin(),"route_request_round_robin_to_replica");
    profile.ordered_decisions.push_back("reserve_logical_kv_per_replica");
    profile.ordered_decisions.push_back("bound_inflight_model_calls_per_replica");
    profile.ordered_decisions.push_back("form_replica_local_microbatch");
    profile.decision_triggers.push_back("kv_handoff_completed");
    profile.ordered_decisions.push_back("wait_for_all_stage_rank_kv_before_decode");
    profile.cache_interactions.push_back("stage_rank_physical_prefix_and_pd_copy");
    profile.supported_features={"continuous_batching","chunked_prefill","composed_parallel","disaggregated_serving","prefix_cache","radix_prefix_cache"};
    profile.unsupported_features={"speculative_decode","preemption_recompute","preemption_swap","native_engine_pipeline_equivalence"};
    return profile;
}

bool contains(const std::vector<std::string> &values, const std::string &value) {
    return std::find(values.begin(), values.end(), value) != values.end();
}

bool has_duplicates(const std::vector<std::string> &values) {
    std::unordered_set<std::string> unique(values.begin(), values.end());
    return unique.size() != values.size();
}

bool same_values(const std::vector<std::string> &actual, const std::vector<std::string> &expected) {
    return actual == expected;
}

TileSim::Core::ContractResult validate_profile(const EngineSemanticProfile &profile) {
    if (profile.engine_type.empty() || profile.semantic_version.empty() ||
        profile.decision_triggers.empty() || profile.owned_state.empty() ||
        profile.ordered_decisions.empty() || profile.tie_breaking_rules.empty() ||
        profile.cache_interactions.empty() || profile.output_contracts.empty()) {
        return TileSim::Core::contract_fail_closed(TileSim::Core::ErrorCategory::ContractViolation,
                                                   "ENGINE_PROFILE_INCOMPLETE",
                                                   "engine semantic profile must declare triggers, "
                                                   "state, ordered decisions, tie-breaking, "
                                                   "cache interactions, and outputs");
    }
    if (has_duplicates(profile.decision_triggers) || has_duplicates(profile.ordered_decisions) ||
        has_duplicates(profile.tie_breaking_rules) || has_duplicates(profile.cache_interactions) ||
        has_duplicates(profile.output_contracts) || has_duplicates(profile.supported_features) ||
        has_duplicates(profile.unsupported_features)) {
        return TileSim::Core::contract_fail_closed(
            TileSim::Core::ErrorCategory::ContractViolation, "ENGINE_PROFILE_DUPLICATED_ENTRY",
            "engine semantic profile entries must be unique");
    }
    const std::unordered_set<std::string> supported(profile.supported_features.begin(),
                                                    profile.supported_features.end());
    for (const std::string &feature : profile.unsupported_features) {
        if (supported.find(feature) != supported.end()) {
            return TileSim::Core::contract_fail_closed(
                TileSim::Core::ErrorCategory::ContractViolation,
                "ENGINE_PROFILE_FEATURE_CONTRADICTION",
                "feature cannot be both supported and unsupported", feature);
        }
    }
    if (profile.engine_type == "vllm" && profile.semantic_version == "vllm.0.6.semantic.v1") {
        const std::vector<std::string> required_triggers = {
            "request_arrival",  "model_execution_completed", "kv_pressure",
            "network_feedback", "kv_offload_completed",      "kv_restore_completed"};
        const std::vector<std::string> required_decisions = {
            "admit_requests",
            "apply_logical_cache_policy",
            "select_decode_requests",
            "select_prefill_requests",
            "form_continuous_batch",
            "select_lower_priority_decode_victims",
            "defer_admission_until_victim_batch_offloaded",
            "wait_for_physical_kv_restore_before_decode",
            "emit_model_execution_calls"};
        const std::vector<std::string> required_ties = {
            "priority_descending", "decode_before_prefill", "arrival_time_ascending",
            "request_id_ascending"};
        if (!same_values(profile.decision_triggers, required_triggers) ||
            !same_values(profile.ordered_decisions, required_decisions) ||
            !same_values(profile.tie_breaking_rules, required_ties)) {
            return TileSim::Core::contract_fail_closed(
                TileSim::Core::ErrorCategory::ContractViolation,
                "ENGINE_VLLM_SEMANTIC_CONTRACT_INCOMPLETE",
                "vLLM semantic version must freeze its trigger, decision and tie-breaking order");
        }
    }
    return TileSim::Core::contract_success();
}

} // namespace

bool EngineSemanticProfileLoadResult::succeeded() const noexcept {
    return result.succeeded();
}

std::vector<EngineSemanticProfile> EngineSemanticProfileRegistry::supported_profiles() {
    return {vllm_profile(), vllm_pd_profile(), vllm_budget_profile(true), vllm_budget_profile(false), fair_prefill_profile(), sglang_profile(), tensorrt_llm_profile(),
        [] {
            auto profile = vllm_budget_profile(true);
            profile.semantic_version = "vllm.v1.running_first_fcfs.v1";
            profile.scheduler_kind = EngineSchedulerKind::RunningFirstFcfs;
            profile.ordered_decisions = {"budget_running_requests", "budget_and_admit_waiting_requests",
                                         "emit_model_execution_calls"};
            profile.tie_breaking_rules = {"running_before_waiting", "engine_enqueue_order"};
            profile.unsupported_features.insert(profile.unsupported_features.end(),
                {"priority_scheduling", "async_batch_submission", "independent_execution_groups"});
            return profile;
        }(),
        parallel_profile(vllm_profile(),"vllm.0.6.tilesim_parallel.v1"),
        [] {
            auto mixed = vllm_budget_profile(true);
            mixed.semantic_version = "vllm.v1.tilesim_parallel.v1";
            mixed.supported_features.push_back("composed_parallel");
            mixed.ordered_decisions.insert(mixed.ordered_decisions.begin(), "route_request_round_robin_to_replica");
            mixed.cache_interactions.push_back("stage_rank_physical_kv");
            return mixed;
        }(),
        parallel_profile(sglang_profile(),"sglang.0.4.tilesim_parallel.v1"),
        parallel_profile(tensorrt_llm_profile(),"tensorrt_llm.0.12.tilesim_parallel.v1")};
}

EngineSemanticProfileLoadResult
EngineSemanticProfileRegistry::load(const std::string &engine_type,
                                    const std::string &semantic_version) noexcept {
    EngineSemanticProfileLoadResult loaded;
    bool known_engine = false;
    for (const EngineSemanticProfile &profile : supported_profiles()) {
        if (profile.engine_type != engine_type) {
            continue;
        }
        known_engine = true;
        if (profile.semantic_version != semantic_version)
            continue;
        loaded.profile = profile;
        loaded.result = validate_profile(loaded.profile);
        return loaded;
    }
    loaded.result = TileSim::Core::contract_fail_closed(
        TileSim::Core::ErrorCategory::UnsupportedFeature,
        known_engine ? "ENGINE_PROFILE_VERSION_UNSUPPORTED" : "ENGINE_TYPE_UNSUPPORTED",
        known_engine ? "semantic profile version is not supported" : "engine type is not supported",
        known_engine ? "$.engine_semantic_version" : "$.engine_type");
    return loaded;
}

TileSim::Core::ContractResult EngineSemanticProfileRegistry::validate_requested_features(
    const EngineSemanticProfile &profile,
    const std::vector<std::string> &requested_features) noexcept {
    std::unordered_set<std::string> seen;
    for (const std::string &feature : requested_features) {
        if (!seen.insert(feature).second) {
            return TileSim::Core::contract_fail_closed(
                TileSim::Core::ErrorCategory::ContractViolation, "ENGINE_FEATURE_DUPLICATED",
                "requested engine features must be unique", feature);
        }
        if (contains(profile.unsupported_features, feature)) {
            return TileSim::Core::contract_fail_closed(
                TileSim::Core::ErrorCategory::UnsupportedFeature,
                "ENGINE_FEATURE_EXPLICITLY_UNSUPPORTED",
                "requested feature is explicitly unsupported by " + profile.semantic_version,
                feature);
        }
        if (!contains(profile.supported_features, feature)) {
            return TileSim::Core::contract_fail_closed(
                TileSim::Core::ErrorCategory::UnsupportedFeature, "ENGINE_FEATURE_NOT_MODELED",
                "requested feature is not modeled by " + profile.semantic_version, feature);
        }
    }
    return TileSim::Core::contract_success();
}

bool uses_iteration_token_budget(const EngineSchedulerKind kind) noexcept {
    return kind == EngineSchedulerKind::JointDecodePrefill || kind == EngineSchedulerKind::PrefillFirst ||
           kind == EngineSchedulerKind::RunningFirstFcfs;
}

std::string to_string(const EngineSchedulerKind kind) {
    switch (kind) {
    case EngineSchedulerKind::DecodeFirst:
        return "decode_first";
    case EngineSchedulerKind::PrefixReuseFirst:
        return "prefix_reuse_first";
    case EngineSchedulerKind::JointDecodePrefill:
        return "joint_decode_prefill";
    case EngineSchedulerKind::PrefillFirst:
        return "prefill_first";
    case EngineSchedulerKind::RunningFirstFcfs:
        return "running_first_fcfs";
    case EngineSchedulerKind::InflightCapacityFirst:
        return "inflight_capacity_first";
    }
    return "unknown";
}

} // namespace Runtime
} // namespace TileSim
