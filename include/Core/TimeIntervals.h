#ifndef TILESIM_CORE_TIME_INTERVALS_H
#define TILESIM_CORE_TIME_INTERVALS_H

#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>

namespace TileSim::Core {
// Input intervals have start <= finish on the same ps clock. A union counts
// concurrent service once; summing task durations would overstate occupancy.
inline uint64_t occupied_interval_time(std::vector<std::pair<uint64_t, uint64_t>> intervals) {
    if (intervals.empty())
        return 0;
    std::sort(intervals.begin(), intervals.end());
    uint64_t occupied = 0;
    uint64_t begin = intervals.front().first;
    uint64_t end = intervals.front().second;
    for (size_t index = 1; index < intervals.size(); ++index) {
        const auto &interval = intervals[index];
        if (interval.first > end) {
            occupied += end - begin;
            begin = interval.first;
            end = interval.second;
        } else {
            end = std::max(end, interval.second);
        }
    }
    // Disjoint nonnegative intervals on a uint64_t clock cannot overflow.
    return occupied + end - begin;
}
} // namespace TileSim::Core
#endif
