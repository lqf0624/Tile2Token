#ifndef TILESIM_ADAPTIVE_SHARED_LINK_H
#define TILESIM_ADAPTIVE_SHARED_LINK_H
#include "Core/DeterministicDesKernel.h"
#include <map>
#include <optional>
#include <set>
namespace TileSim::Core {
// Rational fluid service on integer time, not packets/flits or hardware fidelity.
struct SharedLinkFraction {
    uint64_t numerator = 0, denominator = 1;
};
struct SharedLinkDemand {
    std::string id;
    uint64_t arrival_ps, bytes;
};
struct SharedLinkCapacityChange {
    uint64_t at_ps, bytes_per_ps;
};
struct SharedLinkBoundary {
    uint64_t at_ps = 0, epoch = 0, capacity_bytes_per_ps = 0;
    bool detailed = false;
    std::map<std::string, uint64_t> remaining_bytes;
    // True remaining work = remaining_bytes - fractional service already earned.
    std::map<std::string, SharedLinkFraction> fractional_service;
    std::vector<std::string> completed_dependencies;
};
struct AdaptiveSharedLinkResult {
    DesRunResult run;
    std::map<std::string, uint64_t> completion_ps;
    std::vector<SharedLinkBoundary> boundaries;
    uint64_t served_bytes = 0, fallback_count = 0;
};
// Stateful service controller shared by the formal Fabric and standalone fixture.
// Work is integer service units; Fabric uses bytes*8000 at integer Gbit/s.
struct SharedLinkProgress {
    std::vector<std::string> completed;
    std::optional<uint64_t> wake_ps;
    uint64_t epoch = 0;
    bool stale = false;
};
class SharedLinkService {
  public:
    SharedLinkService(uint64_t capacity, bool adaptive, uint64_t quantum_ps = 1);
    SharedLinkProgress submit(const std::string &id, uint64_t work, uint64_t now);
    SharedLinkProgress capacity(uint64_t rate, uint64_t now);
    SharedLinkProgress wake(uint64_t epoch, uint64_t now);
    const SharedLinkBoundary &state() const {
        return state_;
    }
    uint64_t served_units() const {
        return served_;
    }
    uint64_t fallbacks() const {
        return fallbacks_;
    }

  private:
    SharedLinkProgress transition(const std::string &id, uint64_t work,
                                  std::optional<uint64_t> rate, uint64_t now);
    SharedLinkBoundary state_;
    std::set<std::string> submitted_;
    bool adaptive_;
    uint64_t quantum_, served_ = 0, fallbacks_ = 0;
};
AdaptiveSharedLinkResult
simulate_adaptive_shared_link(const std::vector<SharedLinkDemand> &demands,
                              const std::vector<SharedLinkCapacityChange> &changes,
                              uint64_t capacity_bytes_per_ps, bool adaptive);
} // namespace TileSim::Core
#endif
