#pragma once
#include "Core/JsonValue.h"
#include <cmath>
#include <cstdint>
#include <map>
#include <set>
#include <stdexcept>
#include <string>

namespace TileSim::Core {
struct LogicalHostPhaseWork {
    uint64_t logical_dispatch_ps = 0, command_submit_ps = 0;
    uint64_t prepare_base_ps = 0, prepare_per_member_ps = 0;
    uint64_t return_base_ps = 0, return_per_member_ps = 0;
    uint64_t return_per_prefill_token_ps = 0;
    uint64_t return_per_context_token_ps = 0;
    // Optional empirical shared stall at a batch return, not a device cost.
    uint64_t first_pair_units = 0, period_pair_units = 0, shared_stall_ps = 0;
};
struct LogicalHostWork {
    std::string source_id, scope;
    std::map<std::string, LogicalHostPhaseWork> phases;
};
inline LogicalHostWork parse_logical_host_work(const std::string &json) {
    const auto require = [](bool ok) {
        if (!ok)
            throw std::runtime_error("LOGICAL_HOST_WORK_PROFILE_INVALID");
    };
    require(!json.empty() && json.size() <= 65536);
    const auto root = JsonParser(json).parse();
    require(root.is_object());
    const auto &o = root.as_object();
    const auto keys = [&](const JsonObject &obj, const std::set<std::string> &wanted) {
        require(obj.size() == wanted.size());
        for (const auto &[k, _] : obj)
            require(wanted.count(k));
    };
    keys(o, {"schema_version", "source_id", "scope", "phases"});
    for (const auto &k : {"schema_version", "source_id", "scope"})
        require(o.at(k).is_string() && !o.at(k).as_string().empty() &&
                o.at(k).as_string().size() <= 4096);
    require(o.at("schema_version").as_string() == "tilesim.logical_host_work.v1");
    require(o.at("phases").is_object());
    const auto &phases = o.at("phases").as_object();
    require(!phases.empty() && phases.size() <= 2);
    for (const auto &[phase, _] : phases)
        require(phase == "prefill" || phase == "decode");
    LogicalHostWork out;
    out.source_id = o.at("source_id").as_string();
    out.scope = o.at("scope").as_string();
    for (const auto &[phase, value] : phases) {
        require(value.is_object());
        const auto &p = value.as_object();
        std::set<std::string> allowed{"logical_dispatch_ps", "command_submit_ps", "prepare_base_ps",
                                     "prepare_per_member_ps", "return_base_ps", "return_per_member_ps"};
        const bool per_token = p.count("return_per_prefill_token_ps") != 0;
        if (per_token) {
            require(phase == "prefill" && out.scope == "online_batch_return.v1");
            allowed.insert("return_per_prefill_token_ps");
        }
        const bool per_context = p.count("return_per_context_token_ps");
        if (per_context) {
            require(phase == "decode" && out.scope == "online_batch_return.v1");
            allowed.insert("return_per_context_token_ps");
        }
        const bool shared = p.count("shared_stall_ps");
        if (shared) {
            require(phase == "decode" && out.scope == "online_batch_return.v1");
            allowed.insert({"first_pair_units", "period_pair_units", "shared_stall_ps"});
        }
        keys(p, allowed);
        const auto num = [&](const char *k) {
            require(p.at(k).is_number());
            const auto v = p.at(k).as_number();
            require(std::isfinite(v) && v >= 0 && v <= 1000000000000.0 && std::floor(v) == v);
            return static_cast<uint64_t>(v);
        };
        out.phases[phase] = {num("logical_dispatch_ps"), num("command_submit_ps"),
                             num("prepare_base_ps"),     num("prepare_per_member_ps"),
                             num("return_base_ps"),      num("return_per_member_ps"),
                             per_token ? num("return_per_prefill_token_ps") : 0};
        if (per_context)
            out.phases.at(phase).return_per_context_token_ps = num("return_per_context_token_ps");
        if (shared) {
            auto &work = out.phases.at(phase);
            work.first_pair_units = num("first_pair_units");
            work.period_pair_units = num("period_pair_units");
            work.shared_stall_ps = num("shared_stall_ps");
            require(work.first_pair_units && work.first_pair_units <= work.period_pair_units &&
                    work.shared_stall_ps);
        }
    }
    return out;
}
inline uint64_t host_work_sum(uint64_t base, uint64_t each, uint64_t count) {
    if (each && count > (UINT64_MAX - base) / each)
        throw std::runtime_error("LOGICAL_HOST_WORK_TIME_OVERFLOW");
    return base + each * count;
}
} // namespace TileSim::Core
