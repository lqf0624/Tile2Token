#include "S3_Memory/KVMemory.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace TileSim {
namespace Memory {

namespace {

size_t round_up_to_page(size_t tokens, size_t page_size_tokens) {
    if (page_size_tokens == 0) {
        return tokens;
    }
    const size_t remainder = tokens % page_size_tokens;
    if (remainder == 0) {
        return tokens;
    }
    return tokens + (page_size_tokens - remainder);
}

size_t charged_tokens_for_request(const KVCacheConfig& config, size_t request_tokens) {
    const size_t paged_tokens = round_up_to_page(request_tokens, config.page_size_tokens);
    return static_cast<size_t>(
        std::ceil(static_cast<double>(paged_tokens) * (1.0 + config.fragmentation_overhead)));
}

size_t effective_bank_count(const KVCacheConfig& config) {
    return std::max<size_t>(1, config.num_banks);
}

std::vector<KVPageAllocation> make_page_allocations(KVState& state,
                                                    size_t request_tokens,
                                                    size_t charged_tokens) {
    std::vector<KVPageAllocation> pages;
    const size_t page_size = std::max<size_t>(1, state.config.page_size_tokens);
    const size_t page_count = std::max<size_t>(1, round_up_to_page(request_tokens, page_size) / page_size);
    size_t remaining_used = request_tokens;
    size_t remaining_charged = charged_tokens;
    for (size_t index = 0; index < page_count; ++index) {
        KVPageAllocation page;
        page.page_id = state.next_page_id++;
        if (state.config.placement_policy == "round_robin") {
            page.bank_id = state.next_bank_id % effective_bank_count(state.config);
            state.next_bank_id = (state.next_bank_id + 1) % effective_bank_count(state.config);
        } else {
            page.bank_id = 0;
        }
        const size_t pages_left = page_count - index;
        page.used_tokens = std::min(page_size, remaining_used);
        page.charged_tokens = pages_left == 1
            ? remaining_charged
            : std::max<size_t>(page_size, charged_tokens / page_count);
        remaining_used = page.used_tokens > remaining_used ? 0 : remaining_used - page.used_tokens;
        remaining_charged = page.charged_tokens > remaining_charged ? 0 : remaining_charged - page.charged_tokens;
        pages.push_back(page);
    }
    return pages;
}

void apply_pages(KVState& state, const std::vector<KVPageAllocation>& pages) {
    for (const auto& page : pages) {
        state.bank_used_tokens[page.bank_id] += page.charged_tokens;
    }
}

void remove_pages(KVState& state, const std::vector<KVPageAllocation>& pages) {
    for (const auto& page : pages) {
        auto bank_it = state.bank_used_tokens.find(page.bank_id);
        if (bank_it == state.bank_used_tokens.end()) {
            continue;
        }
        if (page.charged_tokens >= bank_it->second) {
            bank_it->second = 0;
        } else {
            bank_it->second -= page.charged_tokens;
        }
    }
}

std::string select_eviction_candidate(const KVState& state) {
    std::string selected;
    size_t selected_charged = 0;
    uint64_t selected_access = std::numeric_limits<uint64_t>::max();
    for (const auto& [request_id, charged] : state.allocation_charged_tokens) {
        const auto access_it = state.allocation_last_access_step.find(request_id);
        const uint64_t access = access_it == state.allocation_last_access_step.end() ? 0 : access_it->second;
        if (charged > selected_charged || (charged == selected_charged && access < selected_access)) {
            selected = request_id;
            selected_charged = charged;
            selected_access = access;
        }
    }
    return selected;
}

void release_request(KVState& state, const std::string& request_id) {
    const auto token_it = state.allocation_tokens.find(request_id);
    const auto reserved_it = state.allocation_reserved_tokens.find(request_id);
    const auto charged_it = state.allocation_charged_tokens.find(request_id);
    if (token_it == state.allocation_tokens.end() ||
        reserved_it == state.allocation_reserved_tokens.end() ||
        charged_it == state.allocation_charged_tokens.end()) {
        return;
    }

    const auto pages_it = state.allocation_pages.find(request_id);
    if (pages_it != state.allocation_pages.end()) {
        remove_pages(state, pages_it->second);
        state.allocation_pages.erase(pages_it);
    }

    if (charged_it->second > state.used_tokens) {
        state.used_tokens = 0;
    } else {
        state.used_tokens -= charged_it->second;
    }
    if (reserved_it->second > state.reserved_tokens) {
        state.reserved_tokens = 0;
    } else {
        state.reserved_tokens -= reserved_it->second;
    }

    state.allocation_tokens.erase(token_it);
    state.allocation_reserved_tokens.erase(reserved_it);
    state.allocation_charged_tokens.erase(charged_it);
    state.allocation_last_access_step.erase(request_id);
}

} // namespace

KVAllocationResult KVAllocator::try_allocate(KVState& state, size_t request_tokens) const {
    KVAllocationResult result;
    if (request_tokens == 0) {
        result.reason = "zero_request_tokens";
        return result;
    }

    const size_t fragmented_tokens = charged_tokens_for_request(state.config, request_tokens);

    if (state.used_tokens + fragmented_tokens > state.config.capacity_tokens) {
        result.reason = "kv_capacity_exceeded";
        return result;
    }

    state.used_tokens += fragmented_tokens;
    state.reserved_tokens += request_tokens;
    result.allocated = true;
    result.charged_tokens = fragmented_tokens;
    result.reason = "allocated";
    return result;
}

KVAllocationResult KVAllocator::try_allocate(KVState& state,
                                             const std::string& request_id,
                                             size_t request_tokens,
                                             size_t reserved_tokens) const {
    KVAllocationResult result;
    if (request_id.empty()) {
        result.reason = "missing_request_id";
        return result;
    }
    if (request_tokens == 0) {
        result.reason = "zero_request_tokens";
        return result;
    }
    if (reserved_tokens < request_tokens) {
        result.reason = "invalid_kv_reservation";
        return result;
    }
    if (state.allocation_tokens.find(request_id) != state.allocation_tokens.end()) {
        result.reason = "duplicate_request_id";
        return result;
    }

    const size_t charged_tokens = charged_tokens_for_request(state.config, request_tokens);
    while (state.config.enable_eviction &&
           (state.used_tokens + charged_tokens > state.config.capacity_tokens ||
            state.reserved_tokens + reserved_tokens > state.config.capacity_tokens)) {
        const std::string victim = select_eviction_candidate(state);
        if (victim.empty()) {
            break;
        }
        release_request(state, victim);
        result.evicted_request_ids.push_back(victim);
    }
    if (state.used_tokens + charged_tokens > state.config.capacity_tokens) {
        result.reason = "kv_capacity_exceeded";
        return result;
    }
    if (state.reserved_tokens + reserved_tokens > state.config.capacity_tokens) {
        result.reason = "kv_reservation_exceeded";
        return result;
    }
    // Page rounding can make reserved decode growth cost more than its logical tokens.
    size_t available = state.config.capacity_tokens - state.used_tokens;
    for (const auto &[id, reservation] : state.allocation_reserved_tokens) {
        const size_t growth = charged_tokens_for_request(state.config, reservation) -
                              state.allocation_charged_tokens.at(id);
        if (growth > available) {
            result.reason = "kv_capacity_exceeded";
            return result;
        }
        available -= growth;
    }
    if (charged_tokens_for_request(state.config, reserved_tokens) > available) {
        result.reason = "kv_capacity_exceeded";
        return result;
    }

    const auto pages = make_page_allocations(state, request_tokens, charged_tokens);
    apply_pages(state, pages);
    state.used_tokens += charged_tokens;
    state.reserved_tokens += reserved_tokens;
    state.allocation_tokens[request_id] = request_tokens;
    state.allocation_reserved_tokens[request_id] = reserved_tokens;
    state.allocation_charged_tokens[request_id] = charged_tokens;
    state.allocation_pages[request_id] = pages;
    state.allocation_last_access_step[request_id] = 0;

    result.allocated = true;
    result.charged_tokens = charged_tokens;
    result.reserved_tokens = reserved_tokens;
    result.reason = "allocated";
    return result;
}

KVAllocationResult KVAllocator::try_grow(KVState& state,
                                         const std::string& request_id,
                                         size_t additional_tokens) const {
    KVAllocationResult result;
    if (additional_tokens == 0) {
        result.allocated = true;
        result.reason = "allocated";
        return result;
    }

    auto token_it = state.allocation_tokens.find(request_id);
    auto reserved_it = state.allocation_reserved_tokens.find(request_id);
    auto charged_it = state.allocation_charged_tokens.find(request_id);
    if (token_it == state.allocation_tokens.end() ||
        reserved_it == state.allocation_reserved_tokens.end() ||
        charged_it == state.allocation_charged_tokens.end()) {
        result.reason = "allocation_not_found";
        return result;
    }

    const size_t next_tokens = token_it->second + additional_tokens;
    if (next_tokens > reserved_it->second) {
        result.reason = "kv_reservation_exceeded";
        return result;
    }

    const size_t next_charged_tokens = charged_tokens_for_request(state.config, next_tokens);
    const size_t charged_delta = next_charged_tokens > charged_it->second
        ? next_charged_tokens - charged_it->second
        : 0;
    if (state.used_tokens + charged_delta > state.config.capacity_tokens) {
        result.reason = "kv_capacity_exceeded";
        return result;
    }

    state.used_tokens += charged_delta;
    token_it->second = next_tokens;
    charged_it->second = next_charged_tokens;

    result.allocated = true;
    result.charged_tokens = charged_delta;
    result.reserved_tokens = reserved_it->second;
    result.reason = "allocated";
    return result;
}

void KVAllocator::release(KVState& state, size_t charged_tokens) const {
    if (charged_tokens > state.used_tokens) {
        state.used_tokens = 0;
    } else {
        state.used_tokens -= charged_tokens;
    }
}

void KVAllocator::release(KVState& state, const std::string& request_id) const {
    release_request(state, request_id);
}

void KVAllocator::touch(KVState& state, const std::string& request_id, uint64_t logical_step) const {
    if (state.allocation_tokens.find(request_id) == state.allocation_tokens.end()) {
        return;
    }
    state.allocation_last_access_step[request_id] = logical_step;
}

KVFragmentationReport KVAllocator::fragmentation_report(const KVState& state) const {
    KVFragmentationReport report;
    report.reserved_tokens = state.reserved_tokens;
    report.charged_tokens = state.used_tokens;
    report.bank_count = effective_bank_count(state.config);
    for (const auto& [_, tokens] : state.allocation_tokens) {
        report.live_tokens += tokens;
    }
    for (const auto& [_, pages] : state.allocation_pages) {
        report.active_page_count += pages.size();
    }
    report.wasted_tokens = report.charged_tokens > report.live_tokens
        ? report.charged_tokens - report.live_tokens
        : 0;
    report.fragmentation_ratio = report.charged_tokens == 0
        ? 0.0
        : static_cast<double>(report.wasted_tokens) / static_cast<double>(report.charged_tokens);
    for (const auto& [bank_id, tokens] : state.bank_used_tokens) {
        if (tokens >= report.hottest_bank_tokens) {
            report.hottest_bank_id = bank_id;
            report.hottest_bank_tokens = tokens;
        }
    }
    return report;
}

KVPerformanceEstimate KVPerformanceModel::estimate_decode_cost(const KVState& state,
                                                              size_t request_tokens) const {
    KVPerformanceEstimate estimate;
    estimate.working_set_tokens = state.used_tokens + request_tokens;

    if (estimate.working_set_tokens <= state.config.long_context_threshold_tokens) {
        return estimate;
    }

    const double over_threshold =
        static_cast<double>(estimate.working_set_tokens - state.config.long_context_threshold_tokens);
    const double threshold = static_cast<double>(std::max<size_t>(1, state.config.long_context_threshold_tokens));
    const double multiplier_steps = over_threshold / threshold;
    estimate.decode_slowdown_factor = 1.0 + (multiplier_steps * state.config.decode_penalty_per_threshold);
    return estimate;
}

} // namespace Memory
} // namespace TileSim
