#pragma once

#include "Core/JsonValue.h"
#include "Core/TextSupport.h"
#include <cmath>
#include <cstdint>
#include <map>
#include <stdexcept>
#include <string>

namespace TileSim::Core {
// A lower bound for the runner span, not a second serial device service.
struct RunnerPhaseBounds {
    uint64_t dispatch_ps, runner_ps, additional_member_ps, return_ps;
};
struct RunnerEnvelope {
    std::string profile_id;
    uint64_t reference_layers = 0, max_members = 0;
    std::map<std::string, RunnerPhaseBounds> phases;
};
inline RunnerEnvelope parse_runner_envelope(const std::string &value) {
    const auto parsed = JsonParser(value).parse();
    const auto &o = parsed.as_object();
    const auto require = [](bool valid) {
        if (!valid)
            throw std::invalid_argument("RUNNER_ENVELOPE_INVALID");
    };
    const auto num = [&](const JsonObject &s, const char *key, double low, double limit) {
        require(s.count(key) && s.at(key).is_number());
        const double d = s.at(key).as_number();
        require(std::isfinite(d) && d >= low && d <= limit && d == std::floor(d));
        return static_cast<uint64_t>(d);
    };
    RunnerEnvelope out;
    require(o.size() == 5 && get_string(o, "schema_version", "") == "tilesim.runner_envelope.v1");
    out.profile_id = get_string(o, "profile_id", "");
    require(!out.profile_id.empty() && out.profile_id.size() <= 256 &&
            out.profile_id.find_first_of(";\r\n") == std::string::npos);
    out.reference_layers = num(o, "reference_layers", 1, 1000000);
    out.max_members = num(o, "max_members", 1, 1000000);
    require(o.count("phases") && o.at("phases").is_object());
    for (const auto &[phase, item] : o.at("phases").as_object()) {
        require(phase == "prefill" || phase == "decode");
        const auto &p = item.as_object();
        require(p.size() == 4);
        out.phases.emplace(phase, RunnerPhaseBounds{num(p, "dispatch_ps", 0, 1e12),
                                                    num(p, "runner_ps", 1, 1e12),
                                                    num(p, "additional_member_ps", 0, 1e12),
                                                    num(p, "return_ps", 0, 1e12)});
    }
    require(!out.phases.empty());
    return out;
}
} // namespace TileSim::Core
