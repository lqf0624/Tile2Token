#ifndef TILESIM_S3_MEMORY_KV_MEMORY_H
#define TILESIM_S3_MEMORY_KV_MEMORY_H

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace TileSim {
namespace Memory {

struct KVCacheConfig {
    size_t capacity_tokens = 0;
    size_t page_size_tokens = 16;
    double fragmentation_overhead = 0.0;
    size_t long_context_threshold_tokens = 2048;
    double decode_penalty_per_threshold = 0.10;
    size_t num_banks = 1;
    std::string placement_policy = "first_fit";
    bool enable_eviction = false;
    std::string eviction_policy = "none";
};

struct KVPageAllocation {
    size_t page_id = 0;
    size_t bank_id = 0;
    size_t used_tokens = 0;
    size_t charged_tokens = 0;
};

struct KVState {
    KVCacheConfig config;
    size_t used_tokens = 0;
    size_t reserved_tokens = 0;
    std::unordered_map<std::string, size_t> allocation_tokens;
    std::unordered_map<std::string, size_t> allocation_reserved_tokens;
    std::unordered_map<std::string, size_t> allocation_charged_tokens;
    std::unordered_map<std::string, std::vector<KVPageAllocation>> allocation_pages;
    std::unordered_map<std::string, uint64_t> allocation_last_access_step;
    std::unordered_map<size_t, size_t> bank_used_tokens;
    size_t next_page_id = 0;
    size_t next_bank_id = 0;
};

struct KVAllocationResult {
    bool allocated = false;
    size_t charged_tokens = 0;
    size_t reserved_tokens = 0;
    std::string reason;
    std::vector<std::string> evicted_request_ids;
};

struct KVPerformanceEstimate {
    double decode_slowdown_factor = 1.0;
    size_t working_set_tokens = 0;
};

struct KVFragmentationReport {
    size_t live_tokens = 0;
    size_t charged_tokens = 0;
    size_t reserved_tokens = 0;
    size_t wasted_tokens = 0;
    double fragmentation_ratio = 0.0;
    size_t active_page_count = 0;
    size_t bank_count = 0;
    size_t hottest_bank_id = 0;
    size_t hottest_bank_tokens = 0;
};

class KVAllocator {
public:
    KVAllocationResult try_allocate(KVState& state, size_t request_tokens) const;
    KVAllocationResult try_allocate(KVState& state,
                                    const std::string& request_id,
                                    size_t request_tokens,
                                    size_t reserved_tokens) const;
    KVAllocationResult try_grow(KVState& state,
                                const std::string& request_id,
                                size_t additional_tokens) const;
    void release(KVState& state, size_t charged_tokens) const;
    void release(KVState& state, const std::string& request_id) const;
    void touch(KVState& state, const std::string& request_id, uint64_t logical_step) const;
    KVFragmentationReport fragmentation_report(const KVState& state) const;
};

class KVPerformanceModel {
public:
    KVPerformanceEstimate estimate_decode_cost(const KVState& state,
                                               size_t request_tokens) const;
};

} // namespace Memory
} // namespace TileSim

#endif // TILESIM_S3_MEMORY_KV_MEMORY_H
