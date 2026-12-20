#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <stdexcept>
#include <vector>

namespace TileSim::Core {
// Fixed backend rule reference: vllm-project/flash-attention v2.6.2,
// flash_api.cpp + flash_fwd_launch_template.h. This is a workload model,
// not an attestation that an arbitrary installed binary uses these rules.
struct FlashDecodePlan {
    bool grouped_queries = false, causal_kernel = false;
    uint64_t splits = 1, effective_heads = 0, effective_queries = 0;
    uint64_t partial_blocks = 0, combine_blocks = 0, scratch_bytes = 0;
    uint64_t partial_bytes = 0, combine_bytes = 0;
    long double combine_flops = 0;
};
inline FlashDecodePlan flash_decode_plan(uint64_t heads, uint64_t kv_heads, uint64_t dim,
                                         uint64_t batch, uint64_t context, uint64_t page_tokens,
                                         uint64_t table_columns, int64_t window_left,
                                         int64_t window_right, uint64_t sms) {
    if (!heads || heads > 256 || !kv_heads || heads % kv_heads || dim != 128 || !batch ||
        batch > 4096 || !context || context > 1048576 || page_tokens != 16 || !table_columns ||
        table_columns > 65536 || table_columns * page_tokens < context || !sms || sms > 4096 ||
        window_left < -1 || window_right < -1 || window_right > 0)
        throw std::runtime_error("FLASH_DECODE_SCOPE");
    // Windowed truncation and ALiBi require different supported workload rules.
    if (window_left >= 0 && static_cast<uint64_t>(window_left) + 1 < context)
        throw std::runtime_error("FLASH_DECODE_WINDOW_TRUNCATION_UNSUPPORTED");
    FlashDecodePlan p;
    // The backend decides GQA packing BEFORE normalizing an oversized window.
    p.grouped_queries = heads > kv_heads && window_left < 0 && window_right < 0;
    p.effective_heads = p.grouped_queries ? kv_heads : heads;
    p.effective_queries = p.grouped_queries ? heads / kv_heads : 1;
    if (p.effective_queries > 64)
        throw std::runtime_error("FLASH_DECODE_QUERY_TILE_SCOPE");
    const uint64_t allocated_context = table_columns * page_tokens;
    if (window_left >= static_cast<int64_t>(allocated_context))
        window_left = -1;
    if (window_left >= 0)
        throw std::runtime_error("FLASH_DECODE_LOCAL_KERNEL_UNSUPPORTED");
    p.causal_kernel = window_left < 0 && window_right == 0;
    const auto key_blocks = (allocated_context + 127) / 128;
    const auto base_blocks = batch * p.effective_heads;
    const auto slots = 2 * sms; // fixed dispatch assumption in this backend
    if (base_blocks < .8f * slots) {
        std::vector<std::pair<uint64_t, float>> eligible;
        float best = 0;
        const auto limit = std::min<uint64_t>({128, slots, key_blocks});
        for (uint64_t s = 1; s <= limit; ++s) {
            if (s > 1 && (key_blocks + s - 1) / s == (key_blocks + s - 2) / (s - 1))
                continue;
            const float waves = static_cast<float>(base_blocks * s) / slots;
            const float efficiency = waves / std::ceil(waves);
            best = std::max(best, efficiency);
            eligible.push_back({s, efficiency});
        }
        for (const auto &[s, efficiency] : eligible)
            if (efficiency >= .85f * best) {
                p.splits = s;
                break;
            }
    }
    p.partial_blocks = base_blocks * p.splits;
    const auto rows = batch * heads;
    // Logical traffic: packed GQA shares K/V within the query tile. Other
    // variants may read the same KV head in multiple query-head blocks.
    p.partial_bytes = 4 * base_blocks * dim * context + 2 * rows * dim * p.splits +
                      4 * base_blocks * ((context + 15) / 16);
    if (p.splits > 1) {
        p.scratch_bytes = 4 * p.splits * rows * (dim + 1); // FP32 partial output + LSE
        p.partial_bytes += p.scratch_bytes;
        p.combine_blocks = (rows + 3) / 4;
        uint64_t padded_splits = 1;
        while (padded_splits < p.splits)
            padded_splits *= 2;
        p.combine_flops = static_cast<long double>(rows) * (5 * padded_splits + 2 * p.splits * dim);
        p.combine_bytes = p.scratch_bytes + 2 * rows * dim + 4 * rows;
    } else
        p.partial_bytes += 2 * rows * dim + 4 * rows;
    return p;
}
} // namespace TileSim::Core
