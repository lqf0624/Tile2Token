#include "Core/SimulationTypes.h"

#include <cctype>

namespace TileSim {
namespace Core {

namespace {

bool fidelity_capability_satisfies(const std::string &capability, FidelityTier tier) {
    if (capability == "implemented" || capability == "implemented_baseline") {
        return true;
    }
    if (tier == FidelityTier::Analytical) {
        return capability == "reports_only";
    }
    if (tier == FidelityTier::DES) {
        return capability == "implemented_builtin_modules" || capability == "host_contract" ||
               capability == "contract_reporting" || capability == "not_required";
    }
    return false;
}

} // namespace

std::string to_string(FidelityTier tier) {
    switch (tier) {
    case FidelityTier::Analytical:
        return "analytical";
    case FidelityTier::DES:
        return "des";
    case FidelityTier::Cycle:
        return "cycle";
    }
    return "analytical";
}

FidelityTier fidelity_tier_from_string(const std::string &value) {
    std::string normalized;
    normalized.reserve(value.size());
    for (const unsigned char ch : value) {
        if (ch == '_' || ch == '-' || ch == ' ') {
            continue;
        }
        normalized.push_back(static_cast<char>(std::tolower(ch)));
    }
    if (normalized == "des" || normalized == "discreteevent") {
        return FidelityTier::DES;
    }
    if (normalized == "cycle" || normalized == "cycleaccurate" || normalized == "cycleinformed") {
        return FidelityTier::Cycle;
    }
    return FidelityTier::Analytical;
}

const std::vector<SubsystemFidelityCapability> &canonical_subsystem_fidelity_capabilities() {
    static const std::vector<SubsystemFidelityCapability> capabilities = {
        {SubsystemId::S0, "工作负载与追踪", "implemented", "not_required", "not_applicable",
         "not_required", false},
        {SubsystemId::S1, "运行时与策略", "implemented", "implemented_baseline", "not_applicable",
         "required", true},
        {SubsystemId::S2, "执行抽象", "implemented", "not_required", "not_applicable",
         "semantic_boundary", false},
        {SubsystemId::S3, "内存与KV缓存", "implemented", "implemented_baseline", "not_implemented",
         "required", true},
        {SubsystemId::S4, "设备性能", "implemented", "implemented_baseline", "planned", "required",
         true},
        {SubsystemId::S5, "集合通信语义", "implemented", "implemented_baseline", "not_applicable",
         "required", true},
        {SubsystemId::S6, "网络拓扑与互连", "implemented", "implemented_builtin_modules",
         "placeholder_only", "required", true},
        {SubsystemId::S7, "统一仿真内核", "implemented", "host_contract", "not_implemented",
         "host_contract", true},
        {SubsystemId::S8, "校准与验证", "reports_only", "contract_reporting", "reports_only",
         "reporting", false},
        {SubsystemId::S9, "指标与归因", "implemented", "contract_reporting", "not_implemented",
         "reporting", false}};
    return capabilities;
}

const SubsystemFidelityCapability *find_subsystem_fidelity_capability(SubsystemId subsystem) {
    for (const auto &capability : canonical_subsystem_fidelity_capabilities()) {
        if (capability.subsystem == subsystem) {
            return &capability;
        }
    }
    return nullptr;
}

bool subsystem_supports_fidelity(SubsystemId subsystem, FidelityTier tier) {
    return resolve_subsystem_fidelity(subsystem, tier).supported;
}

SubsystemFidelityResolution resolve_subsystem_fidelity(SubsystemId subsystem,
                                                       FidelityTier requested_tier) {
    SubsystemFidelityResolution resolution;
    resolution.subsystem = subsystem;
    resolution.requested_tier = requested_tier;
    const auto *capability = find_subsystem_fidelity_capability(subsystem);
    if (capability == nullptr) {
        resolution.supported = false;
        resolution.fail_closed = true;
        resolution.state = "unsupported";
        resolution.reason = "subsystem_not_registered";
        return resolution;
    }

    std::string capability_state = capability->analytical_capability;
    if (requested_tier == FidelityTier::DES) {
        capability_state = capability->des_capability;
    } else if (requested_tier == FidelityTier::Cycle) {
        capability_state = capability->cycle_capability;
    }

    if (fidelity_capability_satisfies(capability_state, requested_tier)) {
        resolution.supported = true;
        resolution.fail_closed = false;
        resolution.state = capability_state == "not_required" ? "not_required" : "supported";
        resolution.reason =
            capability_state == "not_required" ? "tier_not_required_for_subsystem" : "supported";
        resolution.resolved_tier =
            capability_state == "not_required" ? FidelityTier::Analytical : requested_tier;
        return resolution;
    }

    resolution.supported = false;
    resolution.resolved_tier = FidelityTier::Analytical;
    resolution.state = capability_state;
    if (requested_tier == FidelityTier::Cycle) {
        resolution.fail_closed = true;
        resolution.reason = "cycle_tier_not_implemented";
    } else if (requested_tier == FidelityTier::DES) {
        resolution.fail_closed = false;
        resolution.reason = "des_tier_not_implemented";
    } else {
        resolution.fail_closed = true;
        resolution.reason = "analytical_tier_not_implemented";
    }
    return resolution;
}

std::string range_label(const SimulationRange &range) {
    return to_string(range.from_subsystem) + "->" + to_string(range.to_subsystem);
}

RangeFidelityResolution resolve_range_fidelity(const SimulationRange &range,
                                               FidelityTier requested_tier) {
    RangeFidelityResolution result;
    result.range = range;
    result.requested_tier = requested_tier;
    result.range_label = range_label(range);

    const int from = static_cast<int>(range.from_subsystem);
    const int to = static_cast<int>(range.to_subsystem);
    for (int subsystem_index = from; subsystem_index <= to; ++subsystem_index) {
        const auto subsystem = static_cast<SubsystemId>(subsystem_index);
        auto entry = resolve_subsystem_fidelity(subsystem, requested_tier);
        const auto *capability = find_subsystem_fidelity_capability(subsystem);
        if (capability != nullptr && capability->des_required_for_host_contract &&
            subsystem != SubsystemId::S7) {
            result.des_required_capability_count += 1;
        }
        if (entry.supported) {
            result.supported_entry_count += 1;
        }
        if (entry.fail_closed) {
            result.fail_closed_entry_count += 1;
            result.has_fail_closed_entries = true;
            if (result.dominant_reason.empty()) {
                result.dominant_subsystem = to_string(subsystem);
                result.dominant_reason = entry.reason;
            }
        }
        result.entries.push_back(entry);
    }
    return result;
}

} // namespace Core
} // namespace TileSim
