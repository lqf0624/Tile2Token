#pragma once
#include <algorithm>
#include <cstdint>
namespace TileSim::Core {
// Zero denotes the engine's ordinary no-limit setting.
inline uint64_t attention_prefill_chunk_limit(uint64_t chunk, uint64_t window) {
    return window && (!chunk || chunk > window) ? window : chunk;
}
inline uint64_t attention_window_begin(uint64_t query, uint64_t window) {
    return window && query >= window ? query - window + 1 : 0;
}
inline long double attention_window_pairs(uint64_t begin, uint64_t end, uint64_t window) {
    if (!window)
        return (static_cast<long double>(begin) + end + 1) * (end - begin) / 2;
    const auto ramp_end = std::min(end, window);
    long double result = 0;
    if (begin < ramp_end)
        result = (static_cast<long double>(begin) + ramp_end + 1) * (ramp_end - begin) / 2;
    if (end > std::max(begin, window))
        result += static_cast<long double>(end - std::max(begin, window)) * window;
    return result;
}
} // namespace TileSim::Core
