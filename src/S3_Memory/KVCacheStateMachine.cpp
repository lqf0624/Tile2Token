#include "S3_Memory/KVCacheStateMachine.h"
#include "Core/TextSupport.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <set>
#include <tuple>

namespace TileSim {
namespace Memory {

namespace {

using TileSim::Core::ContractResult;
using TileSim::Core::ErrorCategory;
using TileSim::Core::NetworkDemandRecord;
using TileSim::Core::ResourceFeedback;
using TileSim::Core::ResourceFeedbackKind;
using TileSim::Core::ResourceOperationRecord;
using TileSim::Core::StateOwner;

uint64_t round_up_pages(const uint64_t bytes, const uint64_t page_size) {
    return bytes == 0 ? 0 : 1 + ((bytes - 1) / page_size);
}

uint64_t saturating_page_bytes(const size_t page_count, const uint64_t page_size) {
    if (page_size == 0) {
        return 0;
    }
    const uint64_t max_pages = std::numeric_limits<uint64_t>::max() / page_size;
    if (page_count > max_pages) {
        return std::numeric_limits<uint64_t>::max();
    }
    return static_cast<uint64_t>(page_count) * page_size;
}

bool known_profile_claim_scope(const std::string &value) {
    // Device/KV profiles carry the evidence lane that was available when the
    // profile was produced.  This is intentionally a superset of
    // Core::AllowedClaimScope: synthetic and compatibility checks, as well as
    // awaiting-calibration, are valid profile provenance states but are not
    // real-trace claims.
    return value == "exploratory" || value == "comparative" ||
           value == "calibrated_prediction" || value == "held_out_validation" ||
           value == "awaiting_calibration" || value == "synthetic_consistency" ||
           value == "compatibility_cross_check";
}

bool compatible_profile_provenance(const KVPoolBinding &binding) {
    if (!TileSim::Core::is_valid_calibration_level(binding.calibration_level) ||
        !known_profile_claim_scope(binding.claim_scope))
        return false;
    if (binding.source_mode == "synthetic_trace")
        return binding.calibration_level == "uncalibrated" &&
               (binding.claim_scope == "synthetic_consistency" ||
                binding.claim_scope == "awaiting_calibration" ||
                binding.claim_scope == "exploratory");
    if (binding.source_mode == "compatibility_harness_trace")
        return (binding.calibration_level == "uncalibrated" ||
                binding.calibration_level == "partially_calibrated") &&
               (binding.claim_scope == "compatibility_cross_check" ||
                binding.claim_scope == "awaiting_calibration" ||
                binding.claim_scope == "exploratory" ||
                binding.claim_scope == "comparative");
    if (binding.source_mode != "real_trace" || binding.claim_scope == "synthetic_consistency" ||
        binding.claim_scope == "compatibility_cross_check")
        return false;
    if (binding.claim_scope == "held_out_validation")
        return binding.calibration_level == "held_out_validated";
    if (binding.claim_scope == "calibrated_prediction")
        return binding.calibration_level == "calibrated" ||
               binding.calibration_level == "held_out_validated";
    return true;
}

std::string rank_pool_request_key(const std::string &request_id, const KVPlacementRef &placement) {
    return std::to_string(placement.rank_id.size()) + ":" + placement.rank_id +
           std::to_string(placement.pool_id.size()) + ":" + placement.pool_id + request_id;
}

ContractResult invalid(const std::string &code, const std::string &message,
                       const std::string &field) {
    return TileSim::Core::contract_fail_closed(ErrorCategory::InvalidInput, code, message, field);
}

ResourceOperationRecord make_operation_record(const KVCacheOperation &operation,
                                              const std::string &state,
                                              const uint64_t completion_time_ps) {
    ResourceOperationRecord record;
    record.contract.header.contract_kind = "resource_operation";
    record.contract.header.object_id = operation.operation_id;
    record.contract.operation_id = operation.operation_id;
    record.contract.fragment_id = operation.fragment_id;
    record.contract.resource_kind = "kv_cache";
    record.contract.bytes = operation.bytes;
    record.owner = StateOwner::KvCacheModel;
    record.operation_kind = to_string(operation.kind);
    record.state = state;
    record.start_time_ps = operation.event_time_ps;
    record.completion_time_ps = completion_time_ps;
    record.page_ids = operation.page_ids;
    record.attributes["request_id"] = operation.request_id;
    record.attributes["source_pool"] = operation.source_pool;
    if (operation.kind == KVOperationKind::Migrate)
        record.attributes["transfer_purpose"] = operation.transfer_purpose;
    else if (operation.kind == KVOperationKind::RemoteRead)
        record.attributes["transfer_purpose"] = operation.transfer_purpose == "pd_handoff_copy" ? operation.transfer_purpose : "remote_read";
    record.attributes["destination_pool"] = operation.destination_pool;
    if (operation.schema_version == "tilesim.kv-cache.operation.v2") {
        record.attributes["source_rank_id"] = operation.source.rank_id;
        record.attributes["destination_rank_id"] = operation.destination.rank_id;
        record.attributes["source_device_id"] = operation.source.device_id;
        record.attributes["destination_device_id"] = operation.destination.device_id;
        record.attributes["source_device_profile_id"] = operation.source.device_profile_id;
        record.attributes["destination_device_profile_id"] =
            operation.destination.device_profile_id;
        record.attributes["pd_handoff_id"] = operation.pd_handoff_id;
        record.attributes["disaggregation_group_id"] = operation.disaggregation_group_id;
    }
    return record;
}

std::string field_list_json(const std::vector<std::string> &fields) {
    std::string result = "[";
    for (size_t i = 0; i < fields.size(); ++i) {
        if (i != 0)
            result += ',';
        result += '"';
        result += TileSim::Core::escape_json_string(fields[i]);
        result += '"';
    }
    result += ']';
    return result;
}

} // namespace

KVCacheStateMachine::KVCacheStateMachine(KVCacheStateMachineConfig config)
    : config_(std::move(config)) {}

std::vector<std::string> KVCacheStateMachine::request_page_ids(const std::string& request,const KVPlacementRef& placement) const {
    const auto key=config_.schema_version==kKvCacheStateSchemaVersionV2?rank_pool_request_key(request,placement):request;
    const auto it=request_pages_.find(key);
    return it==request_pages_.end()?std::vector<std::string>{}:it->second;
}

std::string KVCacheStateMachine::request_key(const KVCacheOperation &operation) const {
    if (config_.schema_version != kKvCacheStateSchemaVersionV2)
        return operation.request_id;
    const auto &placement =
        operation.kind == KVOperationKind::Allocate || operation.kind == KVOperationKind::Grow
            ? operation.destination
            : operation.source;
    return rank_pool_request_key(operation.request_id, placement);
}

ContractResult KVCacheStateMachine::validate_placement(const KVCacheOperation &op) const {
    const bool v2 = config_.schema_version == kKvCacheStateSchemaVersionV2;
    if (op.schema_version !=
        (v2 ? "tilesim.kv-cache.operation.v2" : "tilesim.kv-cache.operation.v1"))
        return invalid("KV_OPERATION_VERSION_MISMATCH", "operation and state schema must match",
                       "operation.schema_version");
    if (!v2)
        return TileSim::Core::contract_success();
    if (config_.pool_bindings.empty() ||
        config_.pool_bindings.size() != config_.pool_capacity_bytes.size())
        return invalid("KV_POOL_BINDINGS_INVALID", "v2 requires a binding for every pool",
                       "config.pool_bindings");
    uint64_t physical_capacity = 0;
    for (const auto &[pool, binding] : config_.pool_bindings) {
        const auto capacity = config_.pool_capacity_bytes.find(pool);
        if (binding.rank_id.empty() || binding.device_id.empty() ||
            binding.device_profile_id.empty() ||
            binding.device_profile_schema_version != "tilesim.device-performance.profile.v1" ||
            binding.calibration_asset_id.empty() || binding.claim_scope.empty() ||
            binding.lineage_id.empty() || binding.generation_method.empty() ||
            binding.calibration_level.empty() ||
            (binding.inferred_fields.empty() && binding.observed_fields.empty()) ||
            !compatible_profile_provenance(binding) ||
            capacity == config_.pool_capacity_bytes.end() ||
            capacity->second != binding.capacity_bytes)
            return invalid("KV_POOL_BINDING_INVALID",
                           "pool identity, profile and capacity must be frozen", pool);
        if (binding.capacity_bytes > std::numeric_limits<uint64_t>::max() - physical_capacity)
            return invalid("KV_POOL_CAPACITY_OVERFLOW", "physical pool capacities overflow", pool);
        physical_capacity += binding.capacity_bytes;
    }
    if (config_.capacity_bytes < physical_capacity)
        return invalid("KV_GLOBAL_CAPACITY_BELOW_POOLS",
                       "v2 global accounting must not couple independent pool capacities",
                       "config.capacity_bytes");
    const auto check = [&](const KVPlacementRef &ref, const std::string &pool) -> ContractResult {
        if (ref.rank_id.empty() || ref.device_id.empty() || ref.pool_id.empty() ||
            ref.device_profile_id.empty() || pool != ref.pool_id)
            return invalid("KV_PLACEMENT_IDENTITY_MISSING",
                           "rank, device, pool and profile must match", pool);
        const auto found = config_.pool_bindings.find(pool);
        if (found == config_.pool_bindings.end())
            return invalid("KV_POOL_UNKNOWN", "physical pool is not configured", pool);
        if (found->second.rank_id != ref.rank_id || found->second.device_id != ref.device_id ||
            found->second.device_profile_id != ref.device_profile_id)
            return invalid("KV_PLACEMENT_MISMATCH", "rank/device/profile do not match pool binding",
                           pool);
        return TileSim::Core::contract_success();
    };
    if (op.kind == KVOperationKind::Allocate || op.kind == KVOperationKind::Grow ||
        op.kind == KVOperationKind::Migrate || op.kind == KVOperationKind::RemoteRead) {
        auto result = check(op.destination, op.destination_pool);
        if (!result.succeeded())
            return result;
    }
    if (op.kind == KVOperationKind::Publish || op.kind == KVOperationKind::Release ||
        op.kind == KVOperationKind::Migrate || op.kind == KVOperationKind::RemoteRead) {
        auto result = check(op.source, op.source_pool);
        if (!result.succeeded())
            return result;
    }
    if (op.kind == KVOperationKind::Migrate && op.transfer_purpose == "pd_handoff" &&
        (op.pd_handoff_id.empty() || op.disaggregation_group_id.empty()))
        return invalid("KV_PD_HANDOFF_ID_MISSING", "PD migration needs stable handoff/group IDs",
                       "pd_handoff_id");
    if (op.kind != KVOperationKind::Migrate && !op.pd_handoff_id.empty())
        return invalid("KV_PD_HANDOFF_KIND_INVALID", "only migration may commit PD ownership",
                       "pd_handoff_id");
    return TileSim::Core::contract_success();
}

void KVCacheStateMachine::mark_pages_view_dirty() noexcept {
    ordered_pages_view_dirty_ = true;
}

void KVCacheStateMachine::retire_direct_content(const std::string &key,
                                                const std::string &content_id) {
    const auto previous = content_pages_.find(content_id);
    if (previous == content_pages_.end())
        return;
    const auto &current = request_pages_.at(key);
    const std::unordered_set<std::string> retained(current.begin(), current.end());
    const std::string local_pool =
        config_.schema_version == kKvCacheStateSchemaVersionV2 && !current.empty()
            ? pages_.at(current.front()).residency_pool
            : std::string{};
    for (const auto &page_id : previous->second)
        if (!retained.count(page_id) && (config_.schema_version != kKvCacheStateSchemaVersionV2 ||
                                         pages_.at(page_id).residency_pool == local_pool))
            pages_.at(page_id).direct_content_visible = false;
}

void KVCacheStateMachine::erase_physical_page(const std::string &id) {
    const auto page = pages_.find(id);
    if (page == pages_.end())
        return;
    --resident_page_count_by_pool_.at(page->second.residency_pool);
    const auto content = content_pages_.find(page->second.content_key);
    if (content != content_pages_.end()) {
        content->second.erase(id);
        if (content->second.empty())
            content_pages_.erase(content);
    }
    pages_.erase(page);
}

uint64_t KVCacheStateMachine::retained_prefix_budget() const noexcept {
    return config_.retained_prefix_page_budget
               ? config_.retained_prefix_page_budget
               : (config_.page_size_bytes ? config_.capacity_bytes / config_.page_size_bytes : 0);
}

void KVCacheStateMachine::retain_released_prefix(const std::string &id) {
    const auto found = published_prefixes_.find(id);
    if (found == published_prefixes_.end())
        return;
    const auto sequence = ++prefix_release_sequence_;
    retained_prefix_order_.emplace(sequence, id);
    retained_prefix_sequence_.emplace(id, sequence);
    retained_prefix_pages_ += found->second.size();
    while (retained_prefix_pages_ > retained_prefix_budget()) {
        // Copy the key: erasure invalidates both ordering and alias iterators.
        const std::string oldest = retained_prefix_order_.begin()->second;
        erase_published_prefix(oldest);
    }
}

void KVCacheStateMachine::erase_published_prefix(const std::string &id) {
    const auto found = published_prefixes_.find(id);
    if (found == published_prefixes_.end())
        return;
    const auto retained = retained_prefix_sequence_.find(id);
    if (retained != retained_prefix_sequence_.end()) {
        retained_prefix_pages_ -= found->second.size();
        retained_prefix_order_.erase(retained->second);
        retained_prefix_sequence_.erase(retained);
    }
    for (const auto &entry : found->second) {
        const auto reverse = page_prefix_aliases_.find(entry.page_id);
        if (reverse == page_prefix_aliases_.end())
            continue;
        reverse->second.erase(id);
        if (reverse->second.empty())
            page_prefix_aliases_.erase(reverse);
    }
    published_prefixes_.erase(found);
}

void KVCacheStateMachine::prune_deleted_prefix_pages(const std::vector<std::string> &page_ids) {
    std::unordered_set<std::string> affected;
    for (const auto &page_id : page_ids) {
        const auto found = page_prefix_aliases_.find(page_id);
        if (found == page_prefix_aliases_.end())
            continue;
        affected.insert(found->second.begin(), found->second.end());
        page_prefix_aliases_.erase(found);
    }
    // Visit only affected aliases, once per eviction batch; preserve logical gaps.
    for (const auto &id : affected) {
        const auto found = published_prefixes_.find(id);
        if (found == published_prefixes_.end())
            continue;
        std::vector<PublishedPrefixPage> live;
        for (const auto &entry : found->second)
            if (pages_.count(entry.page_id))
                live.push_back(entry);
        if (live.empty())
            erase_published_prefix(id);
        else {
            if (retained_prefix_sequence_.count(id))
                retained_prefix_pages_ -= found->second.size() - live.size();
            found->second = std::move(live);
        } // Reclaim the obsolete vector capacity too.
    }
}

bool KVCacheStateMachine::ensure_capacity(const uint64_t additional_bytes,
                                          std::vector<std::string> &evicted,
                                          std::vector<std::string> &evicted_pools,
                                          const std::string &pool) {
    if (additional_bytes > config_.capacity_bytes) {
        return false;
    }
    uint64_t current_bytes = used_bytes();
    const auto limit = config_.pool_capacity_bytes.find(pool);
    if (!config_.pool_capacity_bytes.empty() && limit == config_.pool_capacity_bytes.end())
        return false;
    uint64_t pool_bytes = limit == config_.pool_capacity_bytes.end()
                              ? 0
                              : resident_bytes(pool) + reserved_bytes(pool);
    const auto fits = [&]() {
        return current_bytes <= config_.capacity_bytes &&
               additional_bytes <= config_.capacity_bytes - current_bytes &&
               (limit == config_.pool_capacity_bytes.end() ||
                (pool_bytes <= limit->second && additional_bytes <= limit->second - pool_bytes));
    };
    if (fits()) {
        return true;
    }
    if (!config_.enable_eviction) {
        return false;
    }

    std::vector<std::pair<uint64_t, std::string>> selected;
    for (const auto &candidate : evictable_pages_) {
        const bool same_pool = pages_.at(candidate.second).residency_pool == pool;
        // When only this pool is full, evicting another pool cannot create usable space.
        if (!same_pool && current_bytes <= config_.capacity_bytes &&
            additional_bytes <= config_.capacity_bytes - current_bytes)
            continue;
        selected.push_back(candidate);
        if (same_pool && limit != config_.pool_capacity_bytes.end())
            pool_bytes -= config_.page_size_bytes;
        current_bytes =
            current_bytes >= config_.page_size_bytes ? current_bytes - config_.page_size_bytes : 0;
        if (fits()) {
            break;
        }
    }
    if (!fits()) {
        return false;
    }
    std::vector<std::string> deleted;
    for (const auto &[sequence, page_id] : selected) {
        evictable_pages_.erase({sequence, page_id});
        evicted_pools.push_back(pages_.at(page_id).residency_pool);
        erase_physical_page(page_id);
        evicted.push_back(page_id);
        deleted.push_back(page_id);
    }
    prune_deleted_prefix_pages(deleted);
    return true;
}

void KVCacheStateMachine::append_pool_snapshot(KVCacheStepResult &output,
                                               const std::set<std::string> &pools) const {
    if (output.operations.empty())
        return;
    auto &attributes = output.operations.back().attributes;
    attributes["kv_global_used_bytes"] = std::to_string(used_bytes());
    attributes["kv_global_capacity_bytes"] = std::to_string(config_.capacity_bytes);
    for (const auto &pool : pools) {
        if (pool.empty())
            continue;
        attributes["kv_pool_resident_bytes::" + pool] = std::to_string(resident_bytes(pool));
        attributes["kv_pool_reserved_bytes::" + pool] = std::to_string(reserved_bytes(pool));
        const auto capacity = config_.pool_capacity_bytes.find(pool);
        if (capacity != config_.pool_capacity_bytes.end())
            attributes["kv_pool_capacity_bytes::" + pool] = std::to_string(capacity->second);
        const auto binding = config_.pool_bindings.find(pool);
        if (binding != config_.pool_bindings.end()) {
            attributes["kv_pool_profile_id::" + pool] = binding->second.device_profile_id;
            attributes["kv_pool_profile_schema::" + pool] =
                binding->second.device_profile_schema_version;
            attributes["kv_pool_profile_asset_id::" + pool] = binding->second.calibration_asset_id;
            attributes["kv_pool_claim_scope::" + pool] = binding->second.claim_scope;
            attributes["kv_pool_lineage_id::" + pool] = binding->second.lineage_id;
            attributes["kv_pool_source_mode::" + pool] = binding->second.source_mode;
            attributes["kv_pool_generation_method::" + pool] = binding->second.generation_method;
            attributes["kv_pool_calibration_level::" + pool] = binding->second.calibration_level;
            attributes["kv_pool_observed_fields::" + pool] =
                field_list_json(binding->second.observed_fields);
            attributes["kv_pool_inferred_fields::" + pool] =
                field_list_json(binding->second.inferred_fields);
        }
    }
}

void KVCacheStateMachine::append_pressure_feedback(const KVCacheOperation &operation,
                                                   std::vector<ResourceFeedback> &feedback) {
    const bool v2 = config_.schema_version == kKvCacheStateSchemaVersionV2;
    const auto &pool =
        operation.kind == KVOperationKind::Release || operation.kind == KVOperationKind::Publish
            ? operation.source_pool
            : operation.destination_pool;
    const bool next_pressure =
        (v2 ? pool_pressure_ratio(pool) : pressure_ratio()) >= config_.pressure_threshold;
    bool &active = v2 ? pool_pressure_active_[pool] : pressure_active_;
    if (next_pressure == active) {
        return;
    }
    active = next_pressure;
    feedback.push_back({ResourceFeedbackKind::KvPressureChanged, operation.request_id,
                        operation.fragment_id, operation.model_execution_call_id,
                        operation.operation_id, operation.event_time_ps, active,
                        active ? "kv_capacity_pressure" : "kv_pressure_relieved"});
    if (v2) {
        const auto binding = config_.pool_bindings.find(pool);
        if (binding != config_.pool_bindings.end()) {
            feedback.back().destination_rank_id = binding->second.rank_id;
            feedback.back().destination_device_id = binding->second.device_id;
            feedback.back().feedback_domain = "kv_pool:" + pool;
        }
    }
}

KVCacheStepResult KVCacheStateMachine::apply(const KVCacheOperation &operation) noexcept {
    KVCacheStepResult output;
    if (config_.schema_version != kKvCacheStateSchemaVersion &&
        config_.schema_version != kKvCacheStateSchemaVersionV2) {
        output.result = invalid("KV_PROFILE_VERSION_UNSUPPORTED",
                                "KV cache state-machine profile version is unsupported",
                                "config.schema_version");
        return output;
    }
    if (config_.capacity_bytes == 0 || config_.page_size_bytes == 0) {
        output.result =
            invalid("KV_CAPACITY_INVALID", "KV capacity and page size must be non-zero", "config");
        return output;
    }
    for (const auto &[pool, capacity] : config_.pool_capacity_bytes) {
        if (pool.empty() || !capacity || capacity > config_.capacity_bytes) {
            output.result =
                invalid("KV_POOL_CONFIG_INVALID", "pool capacity must fit global capacity", pool);
            return output;
        }
    }
    if (!std::isfinite(config_.pressure_threshold) || config_.pressure_threshold < 0.0 ||
        config_.pressure_threshold > 1.0) {
        output.result = invalid("KV_PRESSURE_THRESHOLD_INVALID",
                                "KV pressure threshold must be finite and in [0, 1]",
                                "config.pressure_threshold");
        return output;
    }
    if (operation.operation_id.empty() || operation.request_id.empty() ||
        operation.fragment_id.empty()) {
        output.result =
            invalid("KV_OPERATION_IDENTITY_MISSING",
                    "KV operations require operation, request, and fragment identity", "operation");
        return output;
    }
    output.result = validate_placement(operation);
    if (!output.succeeded())
        return output;
    const std::string key = request_key(operation);
    if (accepted_operation_ids_.find(operation.operation_id) != accepted_operation_ids_.end()) {
        output.result = TileSim::Core::contract_fail_closed(
            ErrorCategory::ContractViolation, "KV_OPERATION_DUPLICATE",
            "KV operation identifiers must remain unique after acceptance", operation.operation_id);
        return output;
    }

    if (operation.kind == KVOperationKind::Window) {
        const auto begin = operation.range_begin_bytes, end = operation.range_end_bytes;
        const auto pool = operation.destination_pool;
        const auto fail = [&](const char *code) {
            output.result = invalid(code, "invalid or unsafe active KV window transition", key);
            return output;
        };
        if (config_.schema_version != kKvCacheStateSchemaVersion || begin >= end || pool.empty() ||
            operation.bytes != end - begin || operation.content_key.empty() ||
            operation.allow_prefix_reuse || operation.require_prefix_reuse ||
            pending_copy_sources_.count(key))
            return fail("KV_WINDOW_RANGE_OR_MODE_INVALID");
        const auto previous = active_windows_.find(key);
        if (previous != active_windows_.end() &&
            (begin < previous->second.first || end < previous->second.second))
            return fail("KV_WINDOW_NONMONOTONIC");
        const auto existing = request_pages_.find(key);
        std::vector<std::string> old =
            existing == request_pages_.end() ? std::vector<std::string>{} : existing->second;
        for (const auto &[_, pending] : pending_transfers_)
            if (std::find_first_of(old.begin(), old.end(), pending.page_ids.begin(),
                                   pending.page_ids.end()) != old.end())
                return fail("KV_WINDOW_TRANSFER_PENDING");
        std::map<uint64_t, std::string> retained;
        std::vector<std::string> expired;
        uint64_t freed = 0;
        const auto first = begin / config_.page_size_bytes,
                   last = (end - 1) / config_.page_size_bytes;
        for (const auto &id : old) {
            const auto &page = pages_.at(id);
            if (page.allocated_time_ps > operation.event_time_ps || page.residency_pool != pool ||
                page.content_offset_bytes % config_.page_size_bytes ||
                page.content_key != operation.content_key)
                return fail("KV_WINDOW_PAGE_LAYOUT_INVALID");
            const auto index = page.content_offset_bytes / config_.page_size_bytes;
            if (index < first) {
                expired.push_back(id);
                if (page.reference_count == 1)
                    ++freed;
            } else {
                if (index > last || !retained.emplace(index, id).second)
                    return fail("KV_WINDOW_PAGE_LAYOUT_INVALID");
                const auto valid =
                    std::min(config_.page_size_bytes, end - page.content_offset_bytes);
                if (valid > page.valid_bytes && page.reference_count != 1)
                    return fail("KV_WINDOW_SHARED_TAIL_WRITE");
            }
        }
        const uint64_t missing = (last - first + 1) - retained.size();
        const auto count_bytes = [&](uint64_t count) {
            return saturating_page_bytes(count, config_.page_size_bytes);
        };
        // Preflight before changing a single owner reference. No best-effort trim on failure.
        if (count_bytes(missing) > config_.capacity_bytes - used_bytes() + count_bytes(freed))
            return fail("KV_WINDOW_CAPACITY_EXCEEDED");
        const auto limit = config_.pool_capacity_bytes.find(pool);
        if (limit != config_.pool_capacity_bytes.end() &&
            count_bytes(missing) > limit->second - resident_bytes(pool) + count_bytes(freed))
            return fail("KV_WINDOW_POOL_CAPACITY_EXCEEDED");
        erase_published_prefix(key);
        std::vector<std::string> deleted;
        for (const auto &id : expired) {
            auto &page = pages_.at(id);
            --page.reference_count;
            if (!page.reference_count) {
                erase_physical_page(id);
                deleted.push_back(id);
            }
        }
        prune_deleted_prefix_pages(deleted);
        std::vector<std::string> next;
        for (uint64_t index = first;; ++index) {
            const auto offset = index * config_.page_size_bytes;
            auto found = retained.find(index);
            std::string id;
            if (found == retained.end()) {
                KVPhysicalPage page;
                page.page_id = "kv_page_" + std::to_string(page_sequence_++);
                page.content_key = operation.content_key;
                page.residency_pool = pool;
                page.content_offset_bytes = offset;
                page.valid_bytes = std::min(config_.page_size_bytes, end - offset);
                page.ready_time_ps = operation.data_ready ? operation.event_time_ps : UINT64_MAX;
                page.allocated_time_ps = operation.event_time_ps;
                page.reference_count = 1;
                page.direct_content_visible = false;
                page.last_access_sequence = ++access_sequence_;
                id = page.page_id;
                pages_.emplace(id, page);
                ++resident_page_count_by_pool_[pool];
                content_pages_[page.content_key].insert(id);
            } else {
                id = found->second;
                auto &page = pages_.at(id);
                const auto valid = std::min(config_.page_size_bytes, end - offset);
                if (valid > page.valid_bytes) {
                    page.valid_bytes = valid;
                    page.ready_time_ps =
                        operation.data_ready ? operation.event_time_ps : UINT64_MAX;
                }
                page.last_access_sequence = ++access_sequence_;
                page.direct_content_visible = false;
            }
            next.push_back(id);
            if (index == last)
                break;
        }
        request_pages_[key] = next;
        active_windows_[key] = {begin, end};
        output.operations.push_back(
            make_operation_record(operation, "completed", operation.event_time_ps));
        auto &record = output.operations.back();
        record.page_ids = next;
        record.attributes["range_begin_bytes"] = std::to_string(begin);
        record.attributes["range_end_bytes"] = std::to_string(end);
        record.attributes["reclaimed_bytes"] = std::to_string(count_bytes(freed));
        record.attributes["allocated_bytes"] = std::to_string(count_bytes(missing));
        append_pool_snapshot(output, {pool});
        output.feedback.push_back({ResourceFeedbackKind::OperationCompleted, operation.request_id,
                                   operation.fragment_id, operation.model_execution_call_id,
                                   operation.operation_id, operation.event_time_ps, false,
                                   "kv_active_window_updated"});
        append_pressure_feedback(operation, output.feedback);
        accepted_operation_ids_.insert(operation.operation_id);
        mark_pages_view_dirty();
        output.result = TileSim::Core::contract_success();
        return output;
    }
    if (active_windows_.count(key) && operation.kind == KVOperationKind::RemoteRead &&
        active_windows_.at(key).first) {
        output.result =
            invalid("KV_WINDOW_REMOTE_READ_RANGE_UNSUPPORTED",
                    "remote window reads need an absolute-range transfer contract", key);
        return output;
    }
    if (active_windows_.count(key) && operation.kind != KVOperationKind::Publish &&
        operation.kind != KVOperationKind::Release &&
        operation.kind != KVOperationKind::RemoteRead) {
        output.result = invalid("KV_WINDOW_OWNER_OPERATION_UNSUPPORTED",
                                "window owners require an explicit range transition", key);
        return output;
    }
    if (operation.kind == KVOperationKind::Publish) {
        const auto found = request_pages_.find(key);
        if (found == request_pages_.end()) {
            output.result = invalid("KV_PUBLISH_UNKNOWN_REQUEST",
                                    "publishing requires allocated pages", operation.request_id);
            return output;
        }
        std::set<std::string> affected_pools;
        for (const auto &id : found->second)
            affected_pools.insert(pages_.at(id).residency_pool);
        for (const auto &id : found->second) {
            if (pages_.at(id).allocated_time_ps > operation.event_time_ps) {
                output.result = invalid("KV_PUBLISH_BEFORE_ALLOCATION",
                                        "publication cannot precede allocation", id);
                return output;
            }
        }
        for (const auto &id : found->second)
            if (pages_.at(id).ready_time_ps == std::numeric_limits<uint64_t>::max())
                pages_.at(id).ready_time_ps = operation.event_time_ps;
        if (active_windows_.count(key)) {
            output.operations.push_back(
                make_operation_record(operation, "completed", operation.event_time_ps));
            output.operations.back().page_ids = found->second;
            append_pool_snapshot(output, affected_pools);
            output.feedback.push_back({ResourceFeedbackKind::DataReady, operation.request_id,
                                       operation.fragment_id, operation.model_execution_call_id,
                                       operation.operation_id, operation.event_time_ps, false,
                                       "kv_window_data_published"});
            accepted_operation_ids_.insert(operation.operation_id);
            mark_pages_view_dirty();
            output.result = TileSim::Core::contract_success();
            return output;
        }
        auto &published = published_prefixes_[key];
        std::vector<PublishedPrefixPage> snapshot;
        std::unordered_map<std::string, const PublishedPrefixPage *> previous;
        for (const auto &entry : published)
            previous.emplace(entry.page_id, &entry);
        uint64_t logical_offset = 0;
        for (const auto &id : found->second) {
            const auto &page = pages_.at(id);
            uint64_t visible = operation.event_time_ps;
            const auto old = previous.find(id);
            if (old != previous.end() && old->second->offset_bytes == logical_offset &&
                old->second->valid_bytes == page.valid_bytes)
                visible = old->second->published_time_ps;
            snapshot.push_back({id, logical_offset, page.valid_bytes, visible});
            logical_offset += page.valid_bytes;
        }
        erase_published_prefix(key);
        for (const auto &entry : snapshot)
            page_prefix_aliases_[entry.page_id].insert(key);
        if (!snapshot.empty())
            published_prefixes_[key] = std::move(snapshot);
        const auto copy_source = pending_copy_sources_.find(key);
        if (copy_source != pending_copy_sources_.end()) {
            auto &source = pages_.at(copy_source->second);
            affected_pools.insert(source.residency_pool);
            --source.reference_count;
            if (!source.reference_count) {
                if (!config_.enable_eviction || source.content_key.empty()) {
                    erase_physical_page(copy_source->second);
                    prune_deleted_prefix_pages({copy_source->second});
                } else
                    evictable_pages_.emplace(source.last_access_sequence, source.page_id);
            }
            pending_copy_sources_.erase(copy_source);
        }
        output.operations.push_back(
            make_operation_record(operation, "completed", operation.event_time_ps));
        output.operations.back().page_ids = found->second;
        append_pool_snapshot(output, affected_pools);
        output.feedback.push_back({ResourceFeedbackKind::DataReady, operation.request_id,
                                   operation.fragment_id, operation.model_execution_call_id,
                                   operation.operation_id, operation.event_time_ps, false,
                                   "kv_data_published"});
        accepted_operation_ids_.insert(operation.operation_id);
        mark_pages_view_dirty();
        output.result = TileSim::Core::contract_success();
        return output;
    }
    if (operation.kind == KVOperationKind::Release) {
        if (pending_copy_sources_.count(key)) {
            output.result = invalid("KV_RELEASE_COPY_PENDING",
                                    "publish copied prefix before releasing its destination",
                                    operation.request_id);
            return output;
        }
        const auto pending_it = std::find_if(
            pending_transfers_.begin(), pending_transfers_.end(), [&](const auto &entry) {
                if (config_.schema_version != kKvCacheStateSchemaVersionV2 &&
                    entry.second.request_id == operation.request_id)
                    return true;
                const auto found = request_pages_.find(key);
                return found != request_pages_.end() &&
                       std::find_first_of(found->second.begin(), found->second.end(),
                                          entry.second.page_ids.begin(),
                                          entry.second.page_ids.end()) != found->second.end();
            });
        if (pending_it != pending_transfers_.end()) {
            output.result = TileSim::Core::contract_fail_closed(
                ErrorCategory::ContractViolation, "KV_RELEASE_TRANSFER_PENDING",
                "KV release must wait for pending migration and remote-read demands",
                operation.request_id, true);
            return output;
        }
        const auto request_it = request_pages_.find(key);
        if (request_it == request_pages_.end()) {
            output.result = TileSim::Core::contract_fail_closed(
                ErrorCategory::ContractViolation, "KV_RELEASE_REQUEST_UNKNOWN",
                "KV release must reference an allocated request", operation.request_id);
            return output;
        }
        std::set<std::string> affected_pools;
        for (const auto &id : request_it->second) {
            const auto page = pages_.find(id);
            if (page != pages_.end())
                affected_pools.insert(page->second.residency_pool);
        }
        std::vector<std::string> deleted;
        for (const std::string &page_id : request_it->second) {
            auto page_it = pages_.find(page_id);
            if (page_it == pages_.end()) {
                continue;
            }
            if (page_it->second.reference_count > 0) {
                --page_it->second.reference_count;
            }
            page_it->second.last_access_sequence = ++access_sequence_;
            if (page_it->second.reference_count == 0 &&
                (!config_.enable_eviction || page_it->second.content_key.empty() ||
                 active_windows_.count(key))) {
                erase_physical_page(page_id);
                deleted.push_back(page_id);
            } else if (page_it->second.reference_count == 0) {
                evictable_pages_.emplace(page_it->second.last_access_sequence, page_id);
            }
        }
        prune_deleted_prefix_pages(deleted);
        const auto released_page_ids = request_it->second;
        request_pages_.erase(request_it);
        active_windows_.erase(key);
        for (auto i = local_writes_.begin(); i != local_writes_.end();) {
            if (std::get<0>(i->first) == operation.request_id)
                i = local_writes_.erase(i);
            else
                ++i;
        }
        retain_released_prefix(key);
        output.operations.push_back(
            make_operation_record(operation, "completed", operation.event_time_ps));
        output.operations.back().page_ids = released_page_ids;
        append_pool_snapshot(output, affected_pools);
        output.feedback.push_back({ResourceFeedbackKind::OperationCompleted, operation.request_id,
                                   operation.fragment_id, operation.model_execution_call_id,
                                   operation.operation_id, operation.event_time_ps, false,
                                   "kv_released"});
        append_pressure_feedback(operation, output.feedback);
        accepted_operation_ids_.insert(operation.operation_id);
        mark_pages_view_dirty();
        output.result = TileSim::Core::contract_success();
        return output;
    }

    if (operation.bytes == 0) {
        output.result =
            invalid("KV_OPERATION_BYTES_ZERO", "non-release KV operations require non-zero bytes",
                    "operation.bytes");
        return output;
    }

    if (operation.kind == KVOperationKind::Migrate ||
        operation.kind == KVOperationKind::RemoteRead) {
        const auto request_it = request_pages_.find(key);
        if (request_it == request_pages_.end()) {
            output.result = TileSim::Core::contract_fail_closed(
                ErrorCategory::ContractViolation, "KV_TRANSFER_REQUEST_UNKNOWN",
                "KV transfer must reference an allocated request", operation.request_id);
            return output;
        }
        if (operation.source_pool.empty() || operation.destination_pool.empty() ||
            operation.source_pool == operation.destination_pool) {
            output.result =
                invalid("KV_TRANSFER_ENDPOINT_INVALID",
                        "KV transfer requires distinct source and destination pools", "operation");
            return output;
        }
        uint64_t resident_bytes = 0;
        std::vector<std::string> selected_page_ids;
        const auto &candidates = config_.schema_version == kKvCacheStateSchemaVersionV2
                                     ? operation.page_ids
                                     : request_it->second;
        std::set<std::string> unique_pages;
        for (const std::string &page_id : candidates) {
            if (resident_bytes >= operation.bytes) {
                break;
            }
            if (!unique_pages.insert(page_id).second ||
                (config_.schema_version == kKvCacheStateSchemaVersionV2 &&
                 std::find(request_it->second.begin(), request_it->second.end(), page_id) ==
                     request_it->second.end())) {
                output.result =
                    invalid("KV_TRANSFER_PAGE_REFERENCE_INVALID",
                            "page must be unique and owned by the same request and rank", page_id);
                return output;
            }
            const auto page_it = pages_.find(page_id);
            if (page_it == pages_.end() ||
                page_it->second.residency_pool != operation.source_pool ||
                (config_.schema_version == kKvCacheStateSchemaVersionV2 &&
                 page_it->second.owner_rank != operation.source.rank_id)) {
                continue;
            }
            if (page_it->second.ready_time_ps > operation.event_time_ps) {
                output.result = invalid("KV_TRANSFER_DATA_NOT_READY",
                                        "source data must be published before transfer", page_id);
                return output;
            }
            if (operation.kind == KVOperationKind::Migrate &&
                page_it->second.reference_count != 1) {
                output.result = TileSim::Core::contract_fail_closed(
                    ErrorCategory::ContractViolation, "KV_MIGRATION_SHARED_PAGE_UNSUPPORTED",
                    "migration cannot change residency of a prefix-shared physical page", page_id);
                return output;
            }
            const uint64_t remaining_bytes = operation.bytes - resident_bytes;
            if (operation.kind == KVOperationKind::Migrate &&
                page_it->second.valid_bytes > remaining_bytes) {
                output.result = TileSim::Core::contract_fail_closed(
                    ErrorCategory::UnsupportedFeature, "KV_MIGRATION_PARTIAL_PAGE_UNSUPPORTED",
                    "migration bytes must cover complete physical-page payloads", page_id);
                return output;
            }
            selected_page_ids.push_back(page_id);
            resident_bytes += std::min(page_it->second.valid_bytes, remaining_bytes);
        }
        if (resident_bytes < operation.bytes) {
            output.result = TileSim::Core::contract_fail_closed(
                ErrorCategory::ContractViolation, "KV_TRANSFER_BYTES_NOT_RESIDENT",
                "KV transfer bytes exceed source-pool residency", operation.request_id);
            return output;
        }
        if (config_.schema_version == kKvCacheStateSchemaVersionV2 &&
            (operation.page_ids.empty() || operation.page_ids != selected_page_ids)) {
            output.result = invalid("KV_TRANSFER_PAGE_IDS_MISMATCH",
                                    "v2 transfer must bind the ordered physical page set",
                                    "operation.page_ids");
            return output;
        }
        for (const auto &[pending_demand_id, pending] : pending_transfers_) {
            (void)pending_demand_id;
            if (operation.kind != KVOperationKind::Migrate && !pending.migration) {
                continue;
            }
            const bool overlaps =
                std::find_first_of(selected_page_ids.begin(), selected_page_ids.end(),
                                   pending.page_ids.begin(),
                                   pending.page_ids.end()) != selected_page_ids.end();
            if (overlaps) {
                output.result = TileSim::Core::contract_fail_closed(
                    ErrorCategory::ContractViolation, "KV_TRANSFER_PAGE_RESERVED",
                    "KV pages participating in a pending migration cannot be transferred again",
                    operation.request_id, true);
                return output;
            }
        }

        const std::string demand_id = operation.operation_id + "_network";
        if (pending_transfers_.find(demand_id) != pending_transfers_.end()) {
            output.result = TileSim::Core::contract_fail_closed(
                ErrorCategory::ContractViolation, "KV_NETWORK_DEMAND_DUPLICATE",
                "KV transfer demand identity must be unique while pending", demand_id);
            return output;
        }
        if (operation.kind == KVOperationKind::Migrate && !config_.pool_capacity_bytes.empty() &&
            !ensure_capacity(
                saturating_page_bytes(selected_page_ids.size(), config_.page_size_bytes),
                output.evicted_page_ids, output.evicted_pool_ids, operation.destination_pool)) {
            output.result = TileSim::Core::contract_fail_closed(
                ErrorCategory::ContractViolation, "KV_DESTINATION_CAPACITY_EXCEEDED",
                "migration must reserve destination pages before emitting network demand",
                operation.destination_pool, true);
            return output;
        }
        NetworkDemandRecord demand;
        demand.contract.header.contract_kind = "communication_demand";
        demand.contract.header.object_id = demand_id;
        demand.contract.demand_id = demand_id;
        demand.contract.resource_operation_id = operation.operation_id;
        demand.contract.source_endpoint = config_.schema_version == kKvCacheStateSchemaVersionV2
                                              ? operation.source.device_id
                                              : operation.source_pool;
        demand.contract.destination_endpoint =
            config_.schema_version == kKvCacheStateSchemaVersionV2 ? operation.destination.device_id
                                                                   : operation.destination_pool;
        demand.contract.bytes = operation.bytes;
        demand.source_module = "kv_cache";
        demand.collective_type = operation.transfer_purpose == "pd_handoff_copy" ? "kv_handoff" :
            operation.kind == KVOperationKind::RemoteRead
                ? "kv_remote_read"
                : (operation.transfer_purpose == "pd_handoff" ? "kv_handoff" : "kv_migration");
        demand.algorithm_hint = "direct";
        demand.concurrent_streams = false;
        demand.concurrent_flow_count = 1;
        demand.collective_rounds = 1;
        demand.kv_handoff = demand.collective_type == "kv_handoff";
        demand.transfer_purpose = operation.kind == KVOperationKind::RemoteRead && operation.transfer_purpose != "pd_handoff_copy"
                                      ? "remote_read"
                                      : operation.transfer_purpose;
        demand.pd_handoff_id = operation.pd_handoff_id;
        demand.disaggregation_group_id = operation.disaggregation_group_id;
        demand.page_ids = selected_page_ids;
        demand.source_rank_id = operation.source.rank_id;
        demand.destination_rank_id = operation.destination.rank_id;
        demand.source_device_id = operation.source.device_id;
        demand.destination_device_id = operation.destination.device_id;
        demand.source_device_profile_id = operation.source.device_profile_id;
        demand.destination_device_profile_id = operation.destination.device_profile_id;
        demand.earliest_ready_time_ps = operation.event_time_ps;
        demand.order_domain = "kv:" + operation.request_id;
        demand.synchronization_scope =
            operation.kind == KVOperationKind::Migrate ? operation.transfer_purpose : "remote_read";
        demand.completion_condition = "all_bytes_arrived";
        output.network_demands.push_back(demand);
        output.operations.push_back(make_operation_record(operation, "waiting_network", 0));
        output.operations.back().page_ids = selected_page_ids;
        pending_transfers_.emplace(
            demand_id,
            PendingTransfer{demand_id, operation.operation_id, operation.request_id,
                            operation.fragment_id, operation.model_execution_call_id,
                            operation.source_pool, operation.destination_pool, selected_page_ids,
                            operation.bytes, operation.event_time_ps,
                            operation.kind == KVOperationKind::Migrate, operation.transfer_purpose,
                            operation.source, operation.destination, operation.pd_handoff_id,
                            operation.disaggregation_group_id});
        if (operation.kind == KVOperationKind::Migrate)
            reserved_page_count_by_pool_[operation.destination_pool] += selected_page_ids.size();
        output.operations.back().attributes["destination_reserved_bytes"] =
            std::to_string(reserved_bytes(operation.destination_pool));
        output.operations.back().attributes["source_resident_bytes"] =
            std::to_string(this->resident_bytes(operation.source_pool));
        std::set<std::string> affected_pools(output.evicted_pool_ids.begin(),
                                             output.evicted_pool_ids.end());
        affected_pools.insert(operation.source_pool);
        affected_pools.insert(operation.destination_pool);
        append_pool_snapshot(output, affected_pools);
        output.operations.back().attributes["kv_evicted_bytes"] = std::to_string(
            saturating_page_bytes(output.evicted_page_ids.size(), config_.page_size_bytes));
        append_pressure_feedback(operation, output.feedback);
        accepted_operation_ids_.insert(operation.operation_id);
        output.result = TileSim::Core::contract_success();
        return output;
    }

    if (operation.kind == KVOperationKind::Allocate &&
        request_pages_.find(key) != request_pages_.end()) {
        output.result = TileSim::Core::contract_fail_closed(
            ErrorCategory::ContractViolation, "KV_REQUEST_ALREADY_ALLOCATED",
            "KV allocate cannot replace an active request allocation", operation.request_id);
        return output;
    }
    if (operation.kind == KVOperationKind::Grow &&
        request_pages_.find(key) == request_pages_.end()) {
        output.result = TileSim::Core::contract_fail_closed(
            ErrorCategory::ContractViolation, "KV_GROW_REQUEST_UNKNOWN",
            "KV grow must reference an allocated request", operation.request_id);
        return output;
    }
    const std::string residency =
        operation.destination_pool.empty() ? operation.source_pool : operation.destination_pool;
    if (residency.empty()) {
        output.result =
            invalid("KV_RESIDENCY_POOL_MISSING", "KV allocate and grow require a residency pool",
                    "operation.destination_pool");
        return output;
    }

    if (operation.kind == KVOperationKind::Allocate && operation.allow_prefix_reuse &&
        !operation.content_key.empty()) {
        std::vector<PublishedPrefixPage> candidates;
        const auto published = published_prefixes_.find(
            config_.schema_version == kKvCacheStateSchemaVersionV2
                ? rank_pool_request_key(operation.content_key, operation.destination)
                : operation.content_key);
        if (published != published_prefixes_.end()) {
            for (const auto &entry : published->second) {
                const auto page = pages_.find(entry.page_id);
                if (page != pages_.end() && page->second.residency_pool == residency &&
                    page->second.ready_time_ps <= operation.event_time_ps &&
                    entry.published_time_ps <= operation.event_time_ps &&
                    page->second.valid_bytes >= entry.valid_bytes)
                    candidates.push_back(entry);
            }
        } else {
            // Preserve the direct content-key path for callers that allocate ready data.
            const auto content = content_pages_.find(operation.content_key);
            if (content != content_pages_.end())
                for (const auto &page_id : content->second) {
                    const auto &page = pages_.at(page_id);
                    if (page.direct_content_visible && page.residency_pool == residency &&
                        page.ready_time_ps <= operation.event_time_ps)
                        candidates.push_back({page_id, page.content_offset_bytes, page.valid_bytes,
                                              page.ready_time_ps});
                }
        }
        std::sort(candidates.begin(), candidates.end(), [](const auto &a, const auto &b) {
            return std::tie(a.offset_bytes, a.page_id) < std::tie(b.offset_bytes, b.page_id);
        });

        std::vector<std::string> reusable;
        uint64_t reusable_bytes = 0;
        std::string partial_tail_source;
        uint64_t partial_tail_bytes = 0;
        for (const auto &candidate : candidates) {
            const auto offset = candidate.offset_bytes;
            const auto &page_id = candidate.page_id;
            if (offset < reusable_bytes) {
                continue;
            }
            if (offset != reusable_bytes) {
                break;
            }
            const uint64_t remaining_bytes = operation.bytes - reusable_bytes;
            const auto physical_bytes = pages_.at(page_id).valid_bytes;
            if (candidate.valid_bytes < remaining_bytes && candidate.valid_bytes != physical_bytes)
                break; // A snapshot cannot expose a later, unpublished extension.
            if (physical_bytes > remaining_bytes) {
                partial_tail_source = page_id;
                partial_tail_bytes = remaining_bytes;
                reusable_bytes = operation.bytes;
                break;
            }
            reusable.push_back(page_id);
            reusable_bytes += candidate.valid_bytes;
            if (reusable_bytes == operation.bytes) {
                break;
            }
        }
        if (reusable_bytes >= operation.bytes) {
            for (const std::string &page_id : reusable) {
                auto &page = pages_.at(page_id);
                if (page.reference_count == 0) {
                    evictable_pages_.erase({page.last_access_sequence, page_id});
                }
                ++page.reference_count;
            }
            if (!partial_tail_source.empty()) {
                auto &source_page = pages_.at(partial_tail_source);
                if (source_page.reference_count == 0) {
                    evictable_pages_.erase({source_page.last_access_sequence, partial_tail_source});
                }
                ++source_page.reference_count;
                if (!ensure_capacity(config_.page_size_bytes, output.evicted_page_ids,
                                     output.evicted_pool_ids, residency)) {
                    --source_page.reference_count;
                    if (source_page.reference_count == 0) {
                        evictable_pages_.emplace(source_page.last_access_sequence,
                                                 partial_tail_source);
                    }
                    for (const std::string &page_id : reusable) {
                        auto &page = pages_.at(page_id);
                        --page.reference_count;
                        if (page.reference_count == 0) {
                            evictable_pages_.emplace(page.last_access_sequence, page_id);
                        }
                    }
                    reusable.clear();
                } else {
                    const std::string copy_page_id =
                        config_.schema_version == kKvCacheStateSchemaVersionV2
                            ? "kv_page_" + operation.destination.rank_id + "_" +
                                  std::to_string(page_sequence_++)
                            : "kv_page_" + std::to_string(page_sequence_++);
                    KVPhysicalPage copy = source_page;
                    copy.page_id = copy_page_id;
                    copy.valid_bytes = partial_tail_bytes;
                    copy.reference_count = 1;
                    copy.allocated_time_ps = operation.event_time_ps;
                    if (!operation.data_ready) {
                        copy.ready_time_ps = std::numeric_limits<uint64_t>::max();
                        copy.content_key = operation.request_id;
                        copy.direct_content_visible = true;
                    }
                    if (!copy.content_key.empty())
                        content_pages_[copy.content_key].insert(copy_page_id);
                    pages_.emplace(copy_page_id, std::move(copy));
                    ++resident_page_count_by_pool_[residency];
                    reusable.push_back(copy_page_id);
                    if (!operation.data_ready) {
                        pending_copy_sources_.emplace(key, partial_tail_source);
                    } else {
                        --source_page.reference_count;
                        if (source_page.reference_count == 0) {
                            evictable_pages_.emplace(source_page.last_access_sequence,
                                                     partial_tail_source);
                        }
                    }
                }
            }
            if (reusable.empty()) {
                // Fall through to normal allocation when a request-specific logical tail cannot
                // be retained without exceeding physical capacity.
            } else {
                for (const std::string &page_id : reusable) {
                    pages_.at(page_id).last_access_sequence = ++access_sequence_;
                }
                request_pages_[key] = reusable;
                erase_published_prefix(key);
                retire_direct_content(key, operation.request_id);
                output.prefix_reused = true;
                output.operations.push_back(
                    make_operation_record(operation, "completed", operation.event_time_ps));
                output.operations.back().page_ids = reusable;
                std::set<std::string> affected_pools(output.evicted_pool_ids.begin(),
                                                     output.evicted_pool_ids.end());
                affected_pools.insert(residency);
                append_pool_snapshot(output, affected_pools);
                output.operations.back().attributes["kv_evicted_bytes"] = std::to_string(
                    saturating_page_bytes(output.evicted_page_ids.size(), config_.page_size_bytes));
                output.feedback.push_back(
                    {pending_copy_sources_.count(key) ? ResourceFeedbackKind::OperationCompleted
                                                      : ResourceFeedbackKind::DataReady,
                     operation.request_id, operation.fragment_id, operation.model_execution_call_id,
                     operation.operation_id, operation.event_time_ps, false,
                     pending_copy_sources_.count(key) ? "kv_prefix_copy_pending"
                                                      : "kv_prefix_reused"});
                append_pressure_feedback(operation, output.feedback);
                accepted_operation_ids_.insert(operation.operation_id);
                mark_pages_view_dirty();
                output.result = TileSim::Core::contract_success();
                return output;
            }
        }
    }

    if (operation.require_prefix_reuse) {
        output.result = TileSim::Core::contract_fail_closed(
            ErrorCategory::ContractViolation, "KV_PREFIX_NOT_READY",
            "declared prefix must resolve to complete resident ready pages", operation.request_id,
            true);
        return output;
    }
    const bool data_ready = operation.data_ready && !pending_copy_sources_.count(key);
    std::string grow_tail;
    uint64_t fill_tail = 0;
    if (operation.kind == KVOperationKind::Grow && pending_copy_sources_.count(key) &&
        !request_pages_.at(key).empty()) {
        const auto &tail = pages_.at(request_pages_.at(key).back());
        if (tail.reference_count == 1 && tail.residency_pool == residency &&
            tail.valid_bytes < config_.page_size_bytes) {
            grow_tail = tail.page_id;
            fill_tail = std::min(operation.bytes, config_.page_size_bytes - tail.valid_bytes);
        }
    }
    const uint64_t page_count =
        round_up_pages(operation.bytes - fill_tail, config_.page_size_bytes);
    if (page_count > std::numeric_limits<uint64_t>::max() / config_.page_size_bytes) {
        output.result = invalid("KV_PAGE_ACCOUNTING_OVERFLOW",
                                "KV page charging exceeds uint64 capacity", "operation.bytes");
        return output;
    }
    const uint64_t charged_bytes = page_count * config_.page_size_bytes;
    if (!ensure_capacity(charged_bytes, output.evicted_page_ids, output.evicted_pool_ids,
                         residency)) {
        output.result = TileSim::Core::contract_fail_closed(
            ErrorCategory::ContractViolation, "KV_CAPACITY_EXCEEDED",
            "KV operation cannot obtain enough physical pages", operation.request_id, true);
        bool &active = config_.schema_version == kKvCacheStateSchemaVersionV2
                           ? pool_pressure_active_[residency]
                           : pressure_active_;
        if (!active) {
            active = true;
            output.feedback.push_back({ResourceFeedbackKind::KvPressureChanged,
                                       operation.request_id, operation.fragment_id,
                                       operation.model_execution_call_id, operation.operation_id,
                                       operation.event_time_ps, true, "kv_capacity_exceeded"});
            if (config_.schema_version == kKvCacheStateSchemaVersionV2) {
                output.feedback.back().destination_rank_id = operation.destination.rank_id;
                output.feedback.back().destination_device_id = operation.destination.device_id;
                output.feedback.back().feedback_domain = "kv_pool:" + residency;
            }
        }
        return output;
    }

    if (fill_tail) {
        auto &tail = pages_.at(grow_tail);
        tail.valid_bytes += fill_tail;
        if (!data_ready)
            tail.ready_time_ps = std::numeric_limits<uint64_t>::max();
    }
    // A replacement generation has no published alias yet. Do not leave an empty
    // alias that shadows the legacy lookup of explicitly ready content-key pages.
    if (operation.kind == KVOperationKind::Allocate)
        erase_published_prefix(key);
    auto &request_page_ids = request_pages_[key];
    uint64_t content_offset_bytes = 0;
    for (const std::string &page_id : request_page_ids) {
        const auto page_it = pages_.find(page_id);
        if (page_it != pages_.end()) {
            content_offset_bytes += page_it->second.valid_bytes;
        }
    }
    uint64_t remaining = operation.bytes - fill_tail;
    for (uint64_t index = 0; index < page_count; ++index) {
        const std::string page_id = config_.schema_version == kKvCacheStateSchemaVersionV2
                                        ? "kv_page_" + operation.destination.rank_id + "_" +
                                              std::to_string(page_sequence_++)
                                        : "kv_page_" + std::to_string(page_sequence_++);
        KVPhysicalPage page;
        page.page_id = page_id;
        page.content_key = operation.content_key;
        page.residency_pool = residency;
        if (config_.schema_version == kKvCacheStateSchemaVersionV2) {
            page.owner_rank = page.residency_rank = operation.destination.rank_id;
            page.device_id = operation.destination.device_id;
            page.device_profile_id = operation.destination.device_profile_id;
        }
        page.content_offset_bytes = content_offset_bytes;
        page.valid_bytes = std::min(config_.page_size_bytes, remaining);
        page.allocated_time_ps = operation.event_time_ps;
        page.ready_time_ps =
            data_ready ? operation.event_time_ps : std::numeric_limits<uint64_t>::max();
        page.last_access_sequence = ++access_sequence_;
        page.reference_count = 1;
        content_offset_bytes += page.valid_bytes;
        remaining -= page.valid_bytes;
        if (!page.content_key.empty())
            content_pages_[page.content_key].insert(page_id);
        pages_.emplace(page_id, page);
        ++resident_page_count_by_pool_[residency];
        request_page_ids.push_back(page_id);
    }

    if (operation.kind == KVOperationKind::Allocate)
        retire_direct_content(key, operation.request_id);
    output.operations.push_back(
        make_operation_record(operation, "completed", operation.event_time_ps));
    output.operations.back().page_ids = request_page_ids;
    std::set<std::string> affected_pools(output.evicted_pool_ids.begin(),
                                         output.evicted_pool_ids.end());
    affected_pools.insert(residency);
    append_pool_snapshot(output, affected_pools);
    output.operations.back().attributes["kv_evicted_bytes"] = std::to_string(
        saturating_page_bytes(output.evicted_page_ids.size(), config_.page_size_bytes));
    output.feedback.push_back(
        {data_ready ? ResourceFeedbackKind::DataReady : ResourceFeedbackKind::OperationCompleted,
         operation.request_id, operation.fragment_id, operation.model_execution_call_id,
         operation.operation_id, operation.event_time_ps, false,
         data_ready ? (operation.kind == KVOperationKind::Grow ? "kv_grown" : "kv_allocated")
                    : "kv_allocated_pending_data"});
    append_pressure_feedback(operation, output.feedback);
    accepted_operation_ids_.insert(operation.operation_id);
    mark_pages_view_dirty();
    output.result = TileSim::Core::contract_success();
    return output;
}

KVCacheStepResult
KVCacheStateMachine::complete_network_demand(const std::string &demand_id,
                                             const uint64_t completion_time_ps) noexcept {
    KVCacheStepResult output;
    const auto pending_it = pending_transfers_.find(demand_id);
    if (pending_it == pending_transfers_.end()) {
        output.result = TileSim::Core::contract_fail_closed(
            ErrorCategory::ContractViolation, "KV_NETWORK_DEMAND_UNKNOWN",
            "network completion must reference a pending KV demand", demand_id);
        return output;
    }
    const PendingTransfer pending = pending_it->second;
    if (completion_time_ps < pending.earliest_ready_time_ps) {
        output.result = TileSim::Core::contract_fail_closed(
            ErrorCategory::ContractViolation, "KV_NETWORK_COMPLETION_BEFORE_READY",
            "KV network completion cannot precede the demand ready time", demand_id);
        return output;
    }
    if (pending.migration) {
        const std::string source_key =
            config_.schema_version == kKvCacheStateSchemaVersionV2
                ? rank_pool_request_key(pending.request_id, pending.source)
                : pending.request_id;
        const auto request_it = request_pages_.find(source_key);
        if (request_it == request_pages_.end()) {
            output.result = TileSim::Core::contract_fail_closed(
                ErrorCategory::ContractViolation, "KV_MIGRATION_REQUEST_LOST",
                "migration request allocation disappeared before completion", pending.request_id);
            return output;
        }
        const std::set<std::string> request_page_ids(request_it->second.begin(),
                                                     request_it->second.end());
        for (const std::string &page_id : pending.page_ids) {
            const auto page_it = pages_.find(page_id);
            if (request_page_ids.find(page_id) == request_page_ids.end() ||
                page_it == pages_.end() || page_it->second.residency_pool != pending.source_pool) {
                output.result = TileSim::Core::contract_fail_closed(
                    ErrorCategory::ContractViolation, "KV_MIGRATION_PAGE_LOST",
                    "selected migration pages must remain owned and source-resident", page_id);
                return output;
            }
        }
        for (const std::string &page_id : pending.page_ids) {
            auto &page = pages_.at(page_id);
            --resident_page_count_by_pool_.at(pending.source_pool);
            ++resident_page_count_by_pool_[pending.destination_pool];
            page.residency_pool = pending.destination_pool;
            if (config_.schema_version == kKvCacheStateSchemaVersionV2) {
                page.owner_rank = page.residency_rank = pending.destination.rank_id;
                page.device_id = pending.destination.device_id;
                page.device_profile_id = pending.destination.device_profile_id;
            }
            page.ready_time_ps = completion_time_ps;
            page.last_access_sequence = ++access_sequence_;
        }
        if (config_.schema_version == kKvCacheStateSchemaVersionV2 &&
            pending.source.pool_id != pending.destination.pool_id) {
            auto &source_pages = request_pages_.at(source_key);
            const std::string dest_key =
                rank_pool_request_key(pending.request_id, pending.destination);
            auto &dest_pages = request_pages_[dest_key];
            for (const auto &id : pending.page_ids) {
                source_pages.erase(std::find(source_pages.begin(), source_pages.end(), id));
                dest_pages.push_back(id);
            }
            if (source_pages.empty()) {
                request_pages_.erase(source_key);
                // A published alias is tied to the rank/pool namespace that
                // owned its pages.  Once the last source page is transferred,
                // relocate the complete alias to the destination namespace;
                // leaving it under source_key would shadow a later source-side
                // regeneration and make require_prefix_reuse fail closed.
                const auto source_alias = published_prefixes_.find(source_key);
                if (source_alias != published_prefixes_.end()) {
                    auto migrated_alias = source_alias->second;
                    erase_published_prefix(source_key);
                    const auto destination_alias = published_prefixes_.find(dest_key);
                    if (destination_alias != published_prefixes_.end())
                        erase_published_prefix(dest_key);
                    for (const auto &entry : migrated_alias)
                        page_prefix_aliases_[entry.page_id].insert(dest_key);
                    published_prefixes_[dest_key] = std::move(migrated_alias);
                }
            }
        }
        mark_pages_view_dirty();
    }
    KVCacheOperation operation;
    operation.operation_id = pending.operation_id;
    operation.request_id = pending.request_id;
    operation.fragment_id = pending.fragment_id;
    operation.model_execution_call_id = pending.model_execution_call_id;
    operation.kind = pending.migration ? KVOperationKind::Migrate : KVOperationKind::RemoteRead;
    operation.bytes = pending.bytes;
    operation.source_pool = pending.source_pool;
    operation.destination_pool = pending.destination_pool;
    operation.event_time_ps = completion_time_ps;
    operation.transfer_purpose = pending.transfer_purpose;
    if (config_.schema_version == kKvCacheStateSchemaVersionV2) {
        operation.schema_version = "tilesim.kv-cache.operation.v2";
        operation.source = pending.source;
        operation.destination = pending.destination;
        operation.page_ids = pending.page_ids;
        operation.pd_handoff_id = pending.pd_handoff_id;
        operation.disaggregation_group_id = pending.disaggregation_group_id;
    }
    output.operations.push_back(make_operation_record(operation, "completed", completion_time_ps));
    output.operations.back().page_ids = pending.page_ids;
    output.operations.back().start_time_ps = pending.earliest_ready_time_ps;
    output.feedback.push_back(
        {pending.migration && pending.transfer_purpose == "pd_handoff"
             ? ResourceFeedbackKind::PdHandoffReady
             : ResourceFeedbackKind::DataReady,
         pending.request_id, pending.fragment_id, pending.model_execution_call_id,
         pending.operation_id, completion_time_ps, false,
         pending.migration ? "kv_migration_completed" : "kv_remote_read_completed"});
    if (config_.schema_version == kKvCacheStateSchemaVersionV2) {
        auto &feedback = output.feedback.back();
        feedback.resource_operation_id = pending.operation_id;
        feedback.network_demand_id = pending.demand_id;
        feedback.source_rank_id = pending.source.rank_id;
        feedback.destination_rank_id = pending.destination.rank_id;
        feedback.source_device_id = pending.source.device_id;
        feedback.destination_device_id = pending.destination.device_id;
        feedback.transfer_purpose = pending.migration ? pending.transfer_purpose : "remote_read";
        feedback.pd_handoff_id = pending.pd_handoff_id;
        feedback.disaggregation_group_id = pending.disaggregation_group_id;
        feedback.page_ids = pending.page_ids;
    }
    if (pending.migration)
        reserved_page_count_by_pool_.at(pending.destination_pool) -= pending.page_ids.size();
    pending_transfers_.erase(pending_it);
    output.operations.back().attributes["destination_reserved_bytes"] =
        std::to_string(reserved_bytes(operation.destination_pool));
    output.operations.back().attributes["destination_resident_bytes"] =
        std::to_string(resident_bytes(operation.destination_pool));
    append_pool_snapshot(output, {operation.source_pool, operation.destination_pool});
    append_pressure_feedback(operation, output.feedback);
    if (config_.schema_version == kKvCacheStateSchemaVersionV2 && pending.migration) {
        auto source = operation;
        source.destination_pool = operation.source_pool;
        source.destination = operation.source;
        append_pressure_feedback(source, output.feedback);
    }
    output.result = TileSim::Core::contract_success();
    return output;
}

TileSim::Core::ResourceInvariantReport KVCacheStateMachine::check_invariants() const noexcept {
    TileSim::Core::ResourceInvariantReport report;
    if ((config_.schema_version != kKvCacheStateSchemaVersion &&
         config_.schema_version != kKvCacheStateSchemaVersionV2) ||
        config_.capacity_bytes == 0 || config_.page_size_bytes == 0 ||
        !std::isfinite(config_.pressure_threshold) || config_.pressure_threshold < 0.0 ||
        config_.pressure_threshold > 1.0) {
        report.result = invalid("KV_CONFIG_INVARIANT_FAILED",
                                "KV state-machine configuration is invalid", "config");
        return report;
    }
    std::map<std::string, uint64_t> expected_references;
    std::map<std::string, uint64_t> expected_resident_pages;
    for (const auto &[request_id, page_ids] : request_pages_) {
        (void)request_id;
        std::set<std::string> unique_ids;
        for (const std::string &page_id : page_ids) {
            if (!unique_ids.insert(page_id).second || pages_.find(page_id) == pages_.end()) {
                report.result = TileSim::Core::contract_fail_closed(
                    ErrorCategory::ContractViolation, "KV_PAGE_REFERENCE_INVALID",
                    "request page references must be unique and resolve to owned pages", page_id);
                return report;
            }
            ++expected_references[page_id];
        }
    }
    for (const auto &[request_id, source_id] : pending_copy_sources_) {
        if (!request_pages_.count(request_id) || !pages_.count(source_id)) {
            report.result = invalid("KV_COPY_SOURCE_INVARIANT",
                                    "pending copy must retain source and destination", request_id);
            return report;
        }
        ++expected_references[source_id];
    }
    for (const auto &[page_id, page] : pages_) {
        ++expected_resident_pages[page.residency_pool];
        if (config_.schema_version == kKvCacheStateSchemaVersionV2) {
            const auto binding = config_.pool_bindings.find(page.residency_pool);
            if (binding == config_.pool_bindings.end() ||
                page.owner_rank != binding->second.rank_id ||
                page.residency_rank != binding->second.rank_id ||
                page.device_id != binding->second.device_id ||
                page.device_profile_id != binding->second.device_profile_id) {
                report.result =
                    invalid("KV_PAGE_OWNER_INVARIANT_FAILED",
                            "page owner and residency must match physical pool binding", page_id);
                return report;
            }
        }
        if (page.valid_bytes == 0 || page.valid_bytes > config_.page_size_bytes ||
            page.reference_count != expected_references[page_id] || page.residency_pool.empty()) {
            report.result = TileSim::Core::contract_fail_closed(
                ErrorCategory::ContractViolation, "KV_PAGE_INVARIANT_FAILED",
                "page bytes, references, and residency must remain consistent", page_id);
            return report;
        }
        if (config_.page_size_bytes > std::numeric_limits<uint64_t>::max() - report.live_bytes) {
            report.result = TileSim::Core::contract_fail_closed(
                ErrorCategory::ContractViolation, "KV_PAGE_ACCOUNTING_OVERFLOW",
                "owned page bytes exceed uint64 accounting capacity", "pages");
            return report;
        }
        report.live_bytes += config_.page_size_bytes;
        const bool expected_evictable =
            config_.enable_eviction && page.reference_count == 0 && !page.content_key.empty();
        const bool indexed_evictable =
            evictable_pages_.find({page.last_access_sequence, page_id}) != evictable_pages_.end();
        if (expected_evictable != indexed_evictable) {
            report.result = TileSim::Core::contract_fail_closed(
                ErrorCategory::ContractViolation, "KV_EVICTION_INDEX_INVARIANT_FAILED",
                "eviction index must match unreferenced retained physical pages", page_id);
            return report;
        }
    }
    for (const auto &[pool, count] : expected_resident_pages) {
        const auto cached = resident_page_count_by_pool_.find(pool);
        if (cached == resident_page_count_by_pool_.end() || cached->second != count) {
            report.result = invalid("KV_POOL_RESIDENCY_INDEX_INVALID",
                                    "cached residency must match physical pages", pool);
            return report;
        }
    }
    for (const auto &[pool, count] : resident_page_count_by_pool_)
        if (count && expected_resident_pages[pool] != count) {
            report.result = invalid("KV_POOL_RESIDENCY_INDEX_INVALID",
                                    "cached residency must match physical pages", pool);
            return report;
        }
    std::map<std::string, uint64_t> expected_reserved_pages;
    for (const auto &[id, transfer] : pending_transfers_) {
        (void)id;
        if (transfer.migration)
            expected_reserved_pages[transfer.destination_pool] += transfer.page_ids.size();
    }
    for (const auto &[pool, count] : expected_reserved_pages) {
        const auto cached = reserved_page_count_by_pool_.find(pool);
        if (cached == reserved_page_count_by_pool_.end() || cached->second != count) {
            report.result = invalid("KV_POOL_RESERVATION_INDEX_INVALID",
                                    "cached reservations must match pending migration", pool);
            return report;
        }
    }
    for (const auto &[pool, count] : reserved_page_count_by_pool_)
        if (count && expected_reserved_pages[pool] != count) {
            report.result = invalid("KV_POOL_RESERVATION_INDEX_INVALID",
                                    "cached reservations must match pending migration", pool);
            return report;
        }
    for (const auto &[sequence, page_id] : evictable_pages_) {
        const auto page_it = pages_.find(page_id);
        if (page_it == pages_.end() || page_it->second.reference_count != 0 ||
            page_it->second.last_access_sequence != sequence ||
            page_it->second.content_key.empty()) {
            report.result = TileSim::Core::contract_fail_closed(
                ErrorCategory::ContractViolation, "KV_EVICTION_INDEX_INVARIANT_FAILED",
                "eviction index entries must resolve to eligible retained pages", page_id);
            return report;
        }
    }
    for (const auto &[id, entries] : published_prefixes_) {
        if (entries.empty()) {
            report.result = invalid("KV_PREFIX_ALIAS_EMPTY", "empty alias must be reclaimed", id);
            return report;
        }
        for (const auto &entry : entries) {
            const auto reverse = page_prefix_aliases_.find(entry.page_id);
            if (!pages_.count(entry.page_id) || reverse == page_prefix_aliases_.end() ||
                !reverse->second.count(id)) {
                report.result = invalid("KV_PREFIX_ALIAS_INDEX_INVALID",
                                        "alias must resolve to a live page and reverse index", id);
                return report;
            }
        }
    }
    for (const auto &[page_id, ids] : page_prefix_aliases_) {
        if (!pages_.count(page_id) || ids.empty()) {
            report.result = invalid("KV_PREFIX_ALIAS_INDEX_INVALID",
                                    "reverse index must resolve to a live page", page_id);
            return report;
        }
        const auto &page_key = page_id; // C++17 lambdas cannot capture structured bindings.
        for (const auto &id : ids) {
            const auto found = published_prefixes_.find(id);
            if (found == published_prefixes_.end() ||
                std::none_of(
                    found->second.begin(), found->second.end(),
                    [&page_key](const auto &entry) { return entry.page_id == page_key; })) {
                report.result = invalid("KV_PREFIX_ALIAS_INDEX_INVALID",
                                        "reverse index must resolve to an alias", id);
                return report;
            }
        }
    }
    for (const auto &[key, ids] : content_pages_) {
        if (key.empty() || ids.empty()) {
            report.result =
                invalid("KV_CONTENT_INDEX_INVALID", "content index must contain live keys", key);
            return report;
        }
        for (const auto &id : ids) {
            const auto page = pages_.find(id);
            if (page == pages_.end() || page->second.content_key != key) {
                report.result = invalid("KV_CONTENT_INDEX_INVALID",
                                        "content index must resolve matching live pages", id);
                return report;
            }
        }
    }
    for (const auto &[id, page] : pages_) {
        if (page.content_key.empty())
            continue;
        const auto content = content_pages_.find(page.content_key);
        if (content == content_pages_.end() || !content->second.count(id)) {
            report.result = invalid("KV_CONTENT_INDEX_INVALID",
                                    "keyed page must have a content index entry", id);
            return report;
        }
    }
    uint64_t retained_pages = 0;
    for (const auto &[sequence, id] : retained_prefix_order_) {
        const auto found = published_prefixes_.find(id);
        const auto reverse = retained_prefix_sequence_.find(id);
        if (found == published_prefixes_.end() || request_pages_.count(id) ||
            reverse == retained_prefix_sequence_.end() || reverse->second != sequence) {
            report.result = invalid("KV_PREFIX_RETENTION_INDEX_INVALID",
                                    "retained aliases must be inactive and indexed", id);
            return report;
        }
        retained_pages += found->second.size();
    }
    if (retained_prefix_order_.size() != retained_prefix_sequence_.size() ||
        retained_pages != retained_prefix_pages_ || retained_pages > retained_prefix_budget()) {
        report.result =
            invalid("KV_PREFIX_RETENTION_BUDGET_INVALID",
                    "retained alias page entries exceed their budget", "published_prefixes");
        return report;
    }
    report.live_bytes = used_bytes();
    for (const auto &[pool, capacity] : config_.pool_capacity_bytes) {
        const auto resident = resident_bytes(pool), reserved = reserved_bytes(pool);
        if (pool.empty() || !capacity || capacity > config_.capacity_bytes || resident > capacity ||
            reserved > capacity - resident) {
            report.result =
                invalid("KV_POOL_CAPACITY_INVARIANT_FAILED",
                        "pool residency and in-flight reservation exceed capacity", pool);
            return report;
        }
    }
    if (config_.schema_version == kKvCacheStateSchemaVersionV2) {
        KVCacheOperation probe;
        probe.schema_version = "tilesim.kv-cache.operation.v2";
        probe.kind = KVOperationKind::Release;
        // Validate the frozen configuration through the same entry used for operations.
        if (config_.pool_bindings.empty() ||
            config_.pool_bindings.size() != config_.pool_capacity_bytes.size()) {
            report.result =
                invalid("KV_POOL_BINDINGS_INVALID", "v2 pool bindings are incomplete", "config");
            return report;
        }
        for (const auto &[pool, binding] : config_.pool_bindings) {
            probe.source_pool = pool;
            probe.source = {binding.rank_id, binding.device_id, pool, binding.device_profile_id};
            report.result = validate_placement(probe);
            if (!report.succeeded())
                return report;
        }
    }
    if (report.live_bytes > config_.capacity_bytes) {
        report.result = TileSim::Core::contract_fail_closed(
            ErrorCategory::ContractViolation, "KV_CAPACITY_INVARIANT_FAILED",
            "owned page bytes exceed configured capacity", "pages");
        return report;
    }
    for (const auto &[demand_id, transfer] : pending_transfers_) {
        (void)demand_id;
        report.emitted_network_bytes += transfer.bytes;
    }
    for(const auto &[key,write]:local_writes_) {
        const auto &[owner,content,pool]=key;const auto r=request_pages_.find(owner);uint64_t covered=0;
        if(!write.first||r==request_pages_.end()){report.result=invalid("KV_LOCAL_WRITE_STATE_INVALID","written prefix has no owner","kv");return report;}
        for(const auto &id:r->second){const auto &page=pages_.at(id);
            if(page.content_key!=content||page.residency_pool!=pool||page.content_offset_bytes!=covered||page.allocated_time_ps>write.second||page.valid_bytes>UINT64_MAX-covered){report.result=invalid("KV_LOCAL_WRITE_STATE_INVALID","written prefix placement/range invalid","kv");return report;}
            covered+=page.valid_bytes;if(covered>=write.first)break;
        }
        if (covered < write.first) {
            report.result = invalid("KV_LOCAL_WRITE_STATE_INVALID",
                                    "written prefix exceeds resident bytes", "kv");
            return report;
        }
    }
    report.owned_object_count = pages_.size();
    for (const auto &[owner, range] : active_windows_) {
        const auto found = request_pages_.find(owner);
        if (found == request_pages_.end() || range.first >= range.second || found->second.empty()) {
            report.result =
                invalid("KV_WINDOW_STATE_INVALID", "active range has no physical owner", owner);
            return report;
        }
        uint64_t cursor = (range.first / config_.page_size_bytes) * config_.page_size_bytes;
        for (const auto &id : found->second) {
            const auto &page = pages_.at(id);
            if (page.content_offset_bytes != cursor || page.valid_bytes > UINT64_MAX - cursor) {
                report.result = invalid("KV_WINDOW_COVERAGE_INVALID",
                                        "active absolute range has a hole or overlap", id);
                return report;
            }
            cursor += page.valid_bytes;
        }
        if (cursor != range.second) {
            report.result =
                invalid("KV_WINDOW_COVERAGE_INVALID", "active range endpoint differs", owner);
            return report;
        }
    }
    report.result = TileSim::Core::contract_success();
    return report;
}

uint64_t KVCacheStateMachine::ready_prefix_bytes(const std::string &content_key,
                                                 const std::string &pool,
                                                 uint64_t event_time_ps) const noexcept {
    std::string alias = content_key;
    if (config_.schema_version == kKvCacheStateSchemaVersionV2) {
        const auto binding = config_.pool_bindings.find(pool);
        if (binding == config_.pool_bindings.end())
            return 0;
        alias =
            rank_pool_request_key(content_key, {binding->second.rank_id, binding->second.device_id,
                                                pool, binding->second.device_profile_id});
    }
    const auto found = published_prefixes_.find(alias);
    if (found == published_prefixes_.end())
        return 0;
    uint64_t bytes = 0;
    for (const auto &entry : found->second) {
        const auto page = pages_.find(entry.page_id);
        if (entry.offset_bytes != bytes || entry.published_time_ps > event_time_ps ||
            page == pages_.end() || page->second.residency_pool != pool ||
            page->second.ready_time_ps > event_time_ps ||
            page->second.valid_bytes < entry.valid_bytes)
            break;
        bytes += entry.valid_bytes;
    }
    return bytes;
}

uint64_t KVCacheStateMachine::used_bytes() const noexcept {
    uint64_t result = saturating_page_bytes(pages_.size(), config_.page_size_bytes);
    for (const auto &[pool, capacity] : config_.pool_capacity_bytes) {
        (void)capacity;
        const auto reserved = reserved_bytes(pool);
        if (reserved > std::numeric_limits<uint64_t>::max() - result)
            return std::numeric_limits<uint64_t>::max();
        result += reserved;
    }
    return result;
}

uint64_t KVCacheStateMachine::resident_bytes(const std::string &pool) const noexcept {
    const auto found = resident_page_count_by_pool_.find(pool);
    return found == resident_page_count_by_pool_.end()
               ? 0
               : saturating_page_bytes(found->second, config_.page_size_bytes);
}

uint64_t KVCacheStateMachine::reserved_bytes(const std::string &pool) const noexcept {
    if (config_.pool_capacity_bytes.empty())
        return 0;
    const auto found = reserved_page_count_by_pool_.find(pool);
    return found == reserved_page_count_by_pool_.end()
               ? 0
               : saturating_page_bytes(found->second, config_.page_size_bytes);
}

double KVCacheStateMachine::pressure_ratio() const noexcept {
    return config_.capacity_bytes == 0
               ? 1.0
               : static_cast<double>(used_bytes()) / static_cast<double>(config_.capacity_bytes);
}

double KVCacheStateMachine::pool_pressure_ratio(const std::string &pool) const noexcept {
    const auto found = config_.pool_capacity_bytes.find(pool);
    if (found == config_.pool_capacity_bytes.end() || found->second == 0)
        return 1.0;
    return static_cast<double>(resident_bytes(pool) + reserved_bytes(pool)) /
           static_cast<double>(found->second);
}

const std::map<std::string, KVPhysicalPage> &KVCacheStateMachine::pages() const noexcept {
    if (ordered_pages_view_dirty_) {
        ordered_pages_view_.clear();
        ordered_pages_view_.insert(pages_.begin(), pages_.end());
        ordered_pages_view_dirty_ = false;
    }
    return ordered_pages_view_;
}

Core::ContractResult KVCacheStateMachine::validate_local_read(const std::string &owner,const std::string &content,const std::string &pool,uint64_t bytes,uint64_t time,bool exact_prefix) const {
    const auto fail=[](const char *code){return Core::contract_fail_closed(Core::ErrorCategory::ContractViolation,code,"local KV owner/range/readiness contract failed","kv");};
    if(config_.schema_version==kKvCacheStateSchemaVersionV2)return fail("KV_LOCAL_WRITE_V2_BOUNDARY_UNSUPPORTED");
    const auto found=local_writes_.find({owner,content,pool});
    if(!bytes||found==local_writes_.end()||found->second.first<bytes||found->second.second>time)return fail("KV_LOCAL_RANGE_NOT_WRITTEN_OR_READY");
    if(exact_prefix&&found->second.first!=bytes)return fail("KV_LOCAL_WRITTEN_PREFIX_MISMATCH");
    const auto r=request_pages_.find(owner);if(r==request_pages_.end()||!pending_transfers_.empty()||!published_prefixes_.empty())return fail("KV_LOCAL_OWNER_OR_STATE_INVALID");
    uint64_t covered=0;
    for(const auto &id:r->second){const auto it=pages_.find(id);if(it==pages_.end())return fail("KV_LOCAL_PAGE_MISSING");const auto &p=it->second;
        if(p.content_key!=content||p.residency_pool!=pool||p.reference_count!=1||!p.direct_content_visible||p.content_offset_bytes!=covered||p.ready_time_ps>time)return fail("KV_LOCAL_OWNER_PLACEMENT_OR_READY_INVALID");
        if(p.valid_bytes>UINT64_MAX-covered)return fail("KV_LOCAL_RANGE_OVERFLOW");
        covered+=p.valid_bytes;if(covered>=bytes)return Core::contract_success();
    }
    return fail("KV_LOCAL_RESIDENT_RANGE_INCOMPLETE");
}
Core::ContractResult KVCacheStateMachine::commit_local_write(const std::string &owner,const std::string &content,const std::string &pool,uint64_t bytes,uint64_t time) {
    const auto fail=[](const char *code){return Core::contract_fail_closed(Core::ErrorCategory::ContractViolation,code,"local KV write requires exclusive resident pages and monotonic completion","kv");};
    if(config_.schema_version==kKvCacheStateSchemaVersionV2)return fail("KV_LOCAL_WRITE_V2_BOUNDARY_UNSUPPORTED");
    const auto r=request_pages_.find(owner);if(!bytes||r==request_pages_.end()||!pending_transfers_.empty()||!published_prefixes_.empty())return fail("KV_LOCAL_WRITE_OWNER_INVALID");
    const auto prior=local_writes_.find({owner,content,pool});if(prior!=local_writes_.end()&&(bytes<=prior->second.first||time<prior->second.second))return fail("KV_LOCAL_WRITE_DUPLICATE_OR_BACKWARD");
    uint64_t covered=0;std::vector<std::string> touched;
    for(const auto &id:r->second){const auto it=pages_.find(id);if(it==pages_.end())return fail("KV_LOCAL_PAGE_MISSING");const auto &p=it->second;
        if(p.content_key!=content||p.residency_pool!=pool||p.reference_count!=1||!p.direct_content_visible||p.content_offset_bytes!=covered||p.allocated_time_ps>time)return fail("KV_LOCAL_WRITE_PLACEMENT_INVALID");
        if(p.valid_bytes>UINT64_MAX-covered)return fail("KV_LOCAL_RANGE_OVERFLOW");
        covered+=p.valid_bytes;touched.push_back(id);if(covered>=bytes)break;
    }
    if(covered<bytes)return fail("KV_LOCAL_WRITE_RANGE_INCOMPLETE");
    for(const auto &id:touched)pages_.at(id).ready_time_ps=time;
    local_writes_[{owner,content,pool}]={bytes,time};mark_pages_view_dirty();return Core::contract_success();
}

std::string to_string(const KVOperationKind kind) {
    switch (kind) {
    case KVOperationKind::Window:
        return "window";
    case KVOperationKind::Publish:
        return "publish";
    case KVOperationKind::Allocate:
        return "allocate";
    case KVOperationKind::Grow:
        return "grow";
    case KVOperationKind::Release:
        return "release";
    case KVOperationKind::Migrate:
        return "migrate";
    case KVOperationKind::RemoteRead:
        return "remote_read";
    }
    return "unknown";
}

} // namespace Memory
} // namespace TileSim
