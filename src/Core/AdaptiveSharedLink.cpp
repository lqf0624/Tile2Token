#include "Core/AdaptiveSharedLink.h"
#include <algorithm>
#include <limits>
#include <numeric>
#include <set>
#include <stdexcept>
namespace TileSim::Core {
namespace {
// GCC/Clang Linux arithmetic only; prevent silent precision loss in handoffs.
__extension__ typedef unsigned __int128 Wide;
Wide checked_wide_product(Wide a, uint64_t b) {
    if (b && a > ~Wide(0) / b)
        throw std::overflow_error("LINK_FRACTION_TIME_OVERFLOW");
    return a * b;
}
SimulationEventIngressRecord event(const std::string &id, const std::string &kind, uint64_t time,
                                   std::vector<std::string> deps = {}) {
    SimulationEventIngressRecord r;
    r.origin = SimulationEventOrigin::NetworkHardwareResources;
    r.event.header.contract_kind = "simulation_event";
    r.event.header.object_id = id;
    r.event.event_id = id;
    r.event.subject_id = "shared-link";
    r.event.event_kind = kind;
    r.event.event_time_ps = time;
    r.event.dependency_event_ids = std::move(deps);
    return r;
}
} // namespace
SharedLinkService::SharedLinkService(uint64_t rate, bool adaptive, uint64_t quantum)
    : adaptive_(adaptive), quantum_(quantum) {
    if (!rate || !quantum)
        throw std::invalid_argument("LINK_CAPACITY_OR_QUANTUM_INVALID");
    state_.capacity_bytes_per_ps = rate;
}
SharedLinkProgress SharedLinkService::submit(const std::string &id, uint64_t work, uint64_t now) {
    if (id.empty() || !work || submitted_.count(id))
        throw std::invalid_argument("LINK_DEMAND_INVALID_OR_DUPLICATE");
    return transition(id, work, std::nullopt, now);
}
SharedLinkProgress SharedLinkService::capacity(uint64_t rate, uint64_t now) {
    if (!rate)
        throw std::invalid_argument("LINK_CAPACITY_INVALID");
    return transition("", 0, rate, now);
}
SharedLinkProgress SharedLinkService::wake(uint64_t epoch, uint64_t now) {
    if (epoch != state_.epoch) {
        SharedLinkProgress p;
        p.stale = true;
        return p;
    }
    return transition("", 0, std::nullopt, now);
}
SharedLinkProgress SharedLinkService::transition(const std::string &id, uint64_t work,
                                                 std::optional<uint64_t> capacity, uint64_t now) {
    // Validate on a copy; local failures never leave partially advanced link state.
    auto candidate = state_;
    uint64_t served = served_;
    auto completed_ids = submitted_;
    if (now < candidate.at_ps)
        throw std::invalid_argument("LINK_TIME_REVERSED");
    SharedLinkProgress progress;
    if (!candidate.remaining_bytes.empty()) {
        const uint64_t n = candidate.remaining_bytes.size();
        const auto elapsed = now - candidate.at_ps;
        const Wide service = Wide(elapsed) * candidate.capacity_bytes_per_ps;
        const Wide whole = service / n;
        const uint64_t remainder = static_cast<uint64_t>(service % n);
        for (auto &[key, left] : candidate.remaining_bytes) {
            auto fraction = candidate.fractional_service.count(key)
                                ? candidate.fractional_service.at(key)
                                : SharedLinkFraction{};
            const auto common = std::gcd(fraction.denominator, n);
            const Wide denominator = Wide(fraction.denominator) * (n / common);
            if (denominator > std::numeric_limits<uint64_t>::max())
                throw std::overflow_error("LINK_FRACTION_DENOMINATOR_OVERFLOW");
            const Wide numerator = Wide(fraction.numerator) * (n / common) +
                                   Wide(remainder) * (fraction.denominator / common);
            const Wide earned = whole + numerator / denominator;
            const auto used = static_cast<uint64_t>(std::min(Wide(left), earned));
            if (served > std::numeric_limits<uint64_t>::max() - used)
                throw std::overflow_error("LINK_TOTAL_SERVICE_OVERFLOW");
            served += used;
            left -= used;
            if (!left) {
                progress.completed.push_back(key);
                candidate.fractional_service.erase(key);
            } else {
                auto num = static_cast<uint64_t>(numerator % denominator);
                auto den = static_cast<uint64_t>(denominator);
                if (!num)
                    candidate.fractional_service.erase(key);
                else {
                    const auto divisor = std::gcd(num, den);
                    candidate.fractional_service[key] = {num / divisor, den / divisor};
                }
            }
        }
        for (const auto &key : progress.completed) {
            candidate.remaining_bytes.erase(key);
            candidate.completed_dependencies.push_back(key);
        }
    }
    candidate.at_ps = now;
    if (!id.empty()) {
        candidate.remaining_bytes.emplace(id, work);
        completed_ids.insert(id);
    }
    if (capacity)
        candidate.capacity_bytes_per_ps = *capacity;
    const bool detailed =
        !adaptive_ || candidate.remaining_bytes.size() > 1 || capacity.has_value();
    const bool fallback =
        adaptive_ && !candidate.detailed && detailed && !candidate.remaining_bytes.empty();
    candidate.detailed = detailed;
    if (candidate.epoch == std::numeric_limits<uint64_t>::max())
        throw std::overflow_error("LINK_EPOCH_OVERFLOW");
    ++candidate.epoch;
    progress.epoch = candidate.epoch;
    if (!candidate.remaining_bytes.empty()) {
        const auto n = candidate.remaining_bytes.size();
        uint64_t until = std::numeric_limits<uint64_t>::max();
        for (const auto &[key, left] : candidate.remaining_bytes) {
            const auto f = candidate.fractional_service.count(key)
                               ? candidate.fractional_service.at(key)
                               : SharedLinkFraction{};
            const Wide numerator =
                checked_wide_product(Wide(left) * f.denominator - f.numerator, n);
            const Wide denominator = Wide(candidate.capacity_bytes_per_ps) * f.denominator;
            const Wide duration = numerator / denominator + (numerator % denominator != 0);
            if (duration > std::numeric_limits<uint64_t>::max())
                throw std::overflow_error("LINK_TIME_OVERFLOW");
            until = std::min(until, static_cast<uint64_t>(duration));
        }
        const auto delta = detailed ? std::min(quantum_, until) : until;
        if (now > std::numeric_limits<uint64_t>::max() - delta)
            throw std::overflow_error("LINK_TIME_OVERFLOW");
        progress.wake_ps = now + delta;
    }
    state_ = std::move(candidate);
    submitted_ = std::move(completed_ids);
    served_ = served;
    fallbacks_ += fallback;
    return progress;
}
AdaptiveSharedLinkResult
simulate_adaptive_shared_link(const std::vector<SharedLinkDemand> &demands,
                              const std::vector<SharedLinkCapacityChange> &changes,
                              uint64_t capacity, bool adaptive) {
    if (!capacity || demands.empty())
        throw std::invalid_argument("LINK_CAPACITY_OR_DEMAND_INVALID");
    std::set<std::string> ids;
    std::map<std::string, SharedLinkDemand> arrivals;
    std::map<std::string, uint64_t> capacities;
    SimulationEventIngressBatch input;
    for (const auto &d : demands) {
        if (d.id.empty() || !d.bytes || !ids.insert(d.id).second)
            throw std::invalid_argument("LINK_DEMAND_INVALID");
        auto id = "arrival:" + d.id;
        arrivals.emplace(id, d);
        input.records.push_back(event(id, "arrival", d.arrival_ps));
    }
    for (size_t i = 0; i < changes.size(); ++i) {
        if (!changes[i].bytes_per_ps)
            throw std::invalid_argument("LINK_CAPACITY_INVALID");
        auto id = "capacity:" + std::to_string(i);
        capacities[id] = changes[i].bytes_per_ps;
        input.records.push_back(event(id, "capacity", changes[i].at_ps));
    }
    AdaptiveSharedLinkResult out;
    SharedLinkService service(capacity, adaptive);
    uint64_t serial = 0;
    std::map<std::string, uint64_t> service_epochs;
    DesRunConfiguration config;
    config.run_id = "shared-link-fluid";
    config.configuration_digest = "rational-fluid-v2";
    config.max_committed_events = 1000000;
    out.run = DeterministicDesKernel().run(config, input, [&](const auto &current, uint64_t) {
        DesTransition t;
        const auto now = current.event.event_time_ps;
        const auto &kind = current.event.event_kind;
        if (kind == "dependency_complete")
            return t;
        SharedLinkProgress progress;
        if (kind == "arrival") {
            const auto &d = arrivals.at(current.event.event_id);
            progress = service.submit(d.id, d.bytes, now);
        } else if (kind == "capacity") {
            progress = service.capacity(capacities.at(current.event.event_id), now);
        } else {
            progress = service.wake(service_epochs.at(current.event.event_id), now);
        }
        if (progress.stale)
            return t;
        for (const auto &id : progress.completed) {
            out.completion_ps[id] = now;
            t.emitted_events.push_back(
                event("complete:" + id, "dependency_complete", now, {current.event.event_id}));
        }
        if (kind != "service")
            out.boundaries.push_back(service.state());
        if (progress.wake_ps) {
            const auto id = "service:" + std::to_string(serial++);
            service_epochs[id] = progress.epoch;
            t.emitted_events.push_back(event(id, "service", *progress.wake_ps));
        }
        return t;
    });
    out.served_bytes = service.served_units();
    out.fallback_count = service.fallbacks();
    return out;
}
} // namespace TileSim::Core
