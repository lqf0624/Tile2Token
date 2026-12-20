#ifndef TILESIM_S3_MEMORY_KV_CACHE_STATE_MACHINE_H
#define TILESIM_S3_MEMORY_KV_CACHE_STATE_MACHINE_H

#include "Core/ResourceSemanticOperationContracts.h"
#include "Core/ResourceSemanticTypes.h"

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <tuple>
#include <stdexcept>

namespace TileSim {
namespace Memory {

inline constexpr const char *kKvCacheStateSchemaVersion = "tilesim.kv-cache.state.v1";
inline constexpr const char *kKvCacheStateSchemaVersionV2 = "tilesim.kv-cache.state.v2";

struct KVPoolBinding {
    std::string rank_id;
    std::string device_id;
    std::string device_profile_id;
    std::string device_profile_schema_version;
    std::string calibration_asset_id;
    std::string claim_scope;
    std::string lineage_id, source_mode, generation_method, calibration_level;
    std::vector<std::string> observed_fields, inferred_fields;
    uint64_t capacity_bytes = 0;
};

struct KVCacheStateMachineConfig {
    std::string schema_version = kKvCacheStateSchemaVersion;
    uint64_t capacity_bytes = 0;
    uint64_t page_size_bytes = 16 * 1024;
    double pressure_threshold = 0.90;
    bool enable_eviction = true;
    std::map<std::string, uint64_t> pool_capacity_bytes;
    // v2: each physical pool is bound to exactly one rank and device. Legacy
    // fixtures keep using v1 and pool_capacity_bytes unchanged.
    std::map<std::string, KVPoolBinding> pool_bindings;
    // Zero derives the released-alias page-entry budget from physical capacity.
    uint64_t retained_prefix_page_budget = 0;
};

struct KVPhysicalPage {
    std::string page_id;
    std::string content_key;
    std::string residency_pool;
    std::string owner_rank;
    std::string residency_rank;
    std::string device_id;
    std::string device_profile_id;
    uint64_t content_offset_bytes = 0;
    uint64_t valid_bytes = 0;
    uint64_t ready_time_ps = 0;
    uint64_t allocated_time_ps = 0;
    uint64_t last_access_sequence = 0;
    uint64_t reference_count = 0;
    bool direct_content_visible = true;
};

struct KVCacheStepResult {
    TileSim::Core::ContractResult result;
    std::vector<TileSim::Core::ResourceOperationRecord> operations;
    std::vector<TileSim::Core::NetworkDemandRecord> network_demands;
    std::vector<TileSim::Core::ResourceFeedback> feedback;
    std::vector<std::string> evicted_page_ids;
    std::vector<std::string> evicted_pool_ids;
    bool prefix_reused = false;

    bool succeeded() const noexcept {
        return result.succeeded();
    }
};

class KVCacheStateMachine {
  public:
    // Explicit data-only owner state; configuration is rebound by the verified Dense host.
    template<class A> void dense_archive(A &a) { a(published_prefixes_,page_prefix_aliases_,retained_prefix_order_,retained_prefix_sequence_,retained_prefix_pages_,prefix_release_sequence_,pages_,resident_page_count_by_pool_,reserved_page_count_by_pool_,content_pages_,request_pages_,pending_transfers_,pending_copy_sources_,accepted_operation_ids_,evictable_pages_,ordered_pages_view_,ordered_pages_view_dirty_,page_sequence_,access_sequence_,pressure_active_);std::string tag="kv_pool_pressure/v2";a(tag);if(tag!="kv_pool_pressure/v2")throw std::runtime_error("DENSE_SNAPSHOT_POOL_CONTROLLER_MISSING");a(pool_pressure_active_,local_writes_,active_windows_); }

    explicit KVCacheStateMachine(KVCacheStateMachineConfig config);
    // Local inference completion commits a written prefix, distinct from page capacity.
    Core::ContractResult commit_local_write(const std::string &owner,const std::string &content,
        const std::string &pool,uint64_t bytes,uint64_t time_ps);
    Core::ContractResult validate_local_read(const std::string &owner,const std::string &content,
        const std::string &pool,uint64_t bytes,uint64_t time_ps,bool exact_prefix=false) const;


    KVCacheStepResult apply(const KVCacheOperation &operation) noexcept;
    KVCacheStepResult complete_network_demand(const std::string &demand_id,
                                              uint64_t completion_time_ps) noexcept;
    TileSim::Core::ResourceInvariantReport check_invariants() const noexcept;

    uint64_t published_prefix_count() const noexcept {
        return published_prefixes_.size();
    }
    uint64_t published_prefix_page_count() const noexcept {
        uint64_t count = 0;
        for (const auto &entry : published_prefixes_)
            count += entry.second.size();
        return count;
    }
    uint64_t ready_prefix_bytes(const std::string &content_key, const std::string &pool,
                                uint64_t event_time_ps) const noexcept;
    uint64_t used_bytes() const noexcept;
    uint64_t resident_bytes(const std::string &pool) const noexcept;
    uint64_t reserved_bytes(const std::string &pool) const noexcept;
    double pressure_ratio() const noexcept;
    double pool_pressure_ratio(const std::string &pool) const noexcept;
    const std::map<std::string, KVPhysicalPage> &pages() const noexcept;
    std::vector<std::string> request_page_ids(const std::string& request, const KVPlacementRef& placement) const;

  private:
    struct PendingTransfer {
        std::string demand_id;
        std::string operation_id;
        std::string request_id;
        std::string fragment_id;
        std::string model_execution_call_id;
        std::string source_pool;
        std::string destination_pool;
        std::vector<std::string> page_ids;
        uint64_t bytes = 0;
        uint64_t earliest_ready_time_ps = 0;
        bool migration = false;
        std::string transfer_purpose;
        TileSim::Memory::KVPlacementRef source;
        TileSim::Memory::KVPlacementRef destination;
        std::string pd_handoff_id;
        std::string disaggregation_group_id;
    };

    struct PublishedPrefixPage {
        std::string page_id;
        uint64_t offset_bytes = 0;
        uint64_t valid_bytes = 0;
        uint64_t published_time_ps = 0;
    };
    // Non-owning content aliases survive request release, but never pin evicted pages.
    std::unordered_map<std::string, std::vector<PublishedPrefixPage>> published_prefixes_;

    std::unordered_map<std::string, std::unordered_set<std::string>> page_prefix_aliases_;
    void erase_published_prefix(const std::string &id);
    std::map<uint64_t, std::string> retained_prefix_order_;
    std::unordered_map<std::string, uint64_t> retained_prefix_sequence_;
    uint64_t retained_prefix_pages_ = 0;
    uint64_t prefix_release_sequence_ = 0;
    uint64_t retained_prefix_budget() const noexcept;
    void retain_released_prefix(const std::string &id);
    void retire_direct_content(const std::string &key, const std::string &content_id);
    void erase_physical_page(const std::string &id);
    void prune_deleted_prefix_pages(const std::vector<std::string> &page_ids);

    std::map<std::tuple<std::string,std::string,std::string>,std::pair<uint64_t,uint64_t>> local_writes_;
    // Local active-window bounds are not a reusable full-prefix index.
    std::map<std::string, std::pair<uint64_t,uint64_t>> active_windows_;
    KVCacheStateMachineConfig config_;
    std::unordered_map<std::string, KVPhysicalPage> pages_;
    std::unordered_map<std::string, uint64_t> resident_page_count_by_pool_;
    std::unordered_map<std::string, uint64_t> reserved_page_count_by_pool_;
    std::unordered_map<std::string, std::unordered_set<std::string>> content_pages_;
    std::unordered_map<std::string, std::vector<std::string>> request_pages_;
    std::unordered_map<std::string, PendingTransfer> pending_transfers_;
    std::unordered_map<std::string, std::string> pending_copy_sources_;
    std::unordered_set<std::string> accepted_operation_ids_;
    std::set<std::pair<uint64_t, std::string>> evictable_pages_;
    mutable std::map<std::string, KVPhysicalPage> ordered_pages_view_;
    mutable bool ordered_pages_view_dirty_ = true;
    uint64_t page_sequence_ = 0;
    uint64_t access_sequence_ = 0;
    bool pressure_active_ = false;
    std::map<std::string, bool> pool_pressure_active_;

    bool ensure_capacity(uint64_t additional_bytes, std::vector<std::string> &evicted,
                         std::vector<std::string> &evicted_pools,
                         const std::string &pool);
    void append_pool_snapshot(KVCacheStepResult &output,
                              const std::set<std::string> &pools) const;
    void mark_pages_view_dirty() noexcept;
    void append_pressure_feedback(const KVCacheOperation &operation,
                                  std::vector<TileSim::Core::ResourceFeedback> &feedback);
    std::string request_key(const KVCacheOperation &operation) const;
    TileSim::Core::ContractResult validate_placement(const KVCacheOperation &operation) const;
};

std::string to_string(KVOperationKind kind);

} // namespace Memory
} // namespace TileSim

#endif // TILESIM_S3_MEMORY_KV_CACHE_STATE_MACHINE_H
