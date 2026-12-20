#include "Core/DenseModelExecution.h"
#include "Core/TextSupport.h"
#include <cmath>
#include <iomanip>
#include <set>
#include <sstream>
#include <stdexcept>
namespace TileSim::Core {
namespace {
void require(bool ok, const char *why) {
    if (!ok)
        throw std::runtime_error(std::string("DEVICE_PLACEMENT_INVALID: ") + why);
}
} // namespace
void validate_device_placements(const std::map<std::string, DevicePlacementProfile> &profiles) {
    require(profiles.size() <= 4096, "placement budget exceeded");
    for (const auto &[device, p] : profiles) {
        require(!device.empty() && !p.profile_id.empty(), "identity required");
        require(std::isfinite(p.peak_tflops) && p.peak_tflops > 0 && p.peak_tflops <= 1e6 &&
                    std::isfinite(p.memory_bandwidth_GBps) && p.memory_bandwidth_GBps > 0 &&
                    p.memory_bandwidth_GBps <= 1e7 && std::isfinite(p.copy_bandwidth_GBps) &&
                    p.copy_bandwidth_GBps > 0 && p.copy_bandwidth_GBps <= 1e7,
                "invalid device rates");
        require(p.device_memory_bytes > 0 && p.device_memory_bytes <= 9007199254740991ULL &&
                    p.launch_overhead_ps > 0 && p.launch_overhead_ps <= 1000000000000ULL,
                "invalid device capacity or launch latency");
        validate_kernel_efficiency(p.kernel_efficiency);
        if (!p.kernel_efficiency.curves.empty())
            require(p.kernel_efficiency.target_profile_id == p.profile_id &&
                        p.kernel_efficiency.target_peak_tflops == p.peak_tflops &&
                        p.kernel_efficiency.target_memory_GBps == p.memory_bandwidth_GBps &&
                        p.kernel_efficiency.target_launch_ps == p.launch_overhead_ps,
                    "kernel calibration target mismatch");
    }
}
std::map<std::string, DevicePlacementProfile> parse_device_placements(const JsonObject &o) {
    std::map<std::string, DevicePlacementProfile> result;
    require(o.size() <= 4096, "placement budget exceeded");
    for (const auto &[device, value] : o) {
        require(value.is_object(), "profile object required");
        const auto &v = value.as_object();
        std::set<std::string> keys{
            "profile_id",          "peak_tflops",        "memory_bandwidth_GBps",
            "copy_bandwidth_GBps", "launch_overhead_ps", "device_memory_bytes"};
        if (v.count("kernel_efficiency"))
            keys.insert("kernel_efficiency");
        for (const auto *key : {"schema_version", "calibration_asset_id", "claim_scope",
                                "kv_capacity_bytes", "lineage_id", "source_mode",
                                "generation_method", "calibration_level", "observed_fields",
                                "inferred_fields"})
            if (v.count(key)) keys.insert(key);
        require(v.size() == keys.size(), "incomplete profile");
        for (const auto &[key, field] : v) {
            (void)field;
            require(keys.count(key), "unknown profile field");
        }
        const auto number = [&](const char *key, bool integer) {
            const auto &n = v.at(key);
            require(n.is_number() && std::isfinite(n.as_number()) && n.as_number() >= 0 &&
                        n.as_number() <= 9007199254740991. &&
                        (!integer || std::floor(n.as_number()) == n.as_number()),
                    "invalid number");
            return n.as_number();
        };
        DevicePlacementProfile p;
        require(v.at("profile_id").is_string(), "profile identity required");
        p.profile_id = v.at("profile_id").as_string();
        for (const auto *key : {"schema_version", "calibration_asset_id", "claim_scope",
                                "lineage_id", "source_mode", "generation_method",
                                "calibration_level"})
            if (v.count(key)) {
                require(v.at(key).is_string(), "profile lineage must be a string");
                const auto &s = v.at(key).as_string();
                if (std::string(key) == "schema_version") p.schema_version = s;
                else if (std::string(key) == "calibration_asset_id") p.calibration_asset_id = s;
                else if (std::string(key) == "claim_scope") p.claim_scope = s;
                else if (std::string(key) == "lineage_id") p.lineage_id = s;
                else if (std::string(key) == "source_mode") p.source_mode = s;
                else if (std::string(key) == "generation_method") p.generation_method = s;
                else p.calibration_level = s;
            }
        for (const auto *key : {"observed_fields", "inferred_fields"})
            if (v.count(key)) {
                require(v.at(key).is_array(), "profile field provenance must be an array");
                auto &fields = std::string(key) == "observed_fields" ? p.observed_fields : p.inferred_fields;
                for (const auto &item : v.at(key).as_array()) {
                    require(item.is_string() && !item.as_string().empty(), "profile field identity required");
                    fields.push_back(item.as_string());
                }
            }
        if (v.count("kv_capacity_bytes"))
            p.kv_capacity_bytes = static_cast<uint64_t>(number("kv_capacity_bytes", true));
        p.peak_tflops = number("peak_tflops", false);
        p.memory_bandwidth_GBps = number("memory_bandwidth_GBps", false);
        p.copy_bandwidth_GBps = number("copy_bandwidth_GBps", false);
        p.launch_overhead_ps = static_cast<uint64_t>(number("launch_overhead_ps", true));
        p.device_memory_bytes = static_cast<uint64_t>(number("device_memory_bytes", true));
        if (v.count("kernel_efficiency")) {
            require(v.at("kernel_efficiency").is_object(), "kernel profile object required");
            p.kernel_efficiency = parse_kernel_efficiency(v.at("kernel_efficiency").as_object());
        }
        result.emplace(device, std::move(p));
    }
    validate_device_placements(result);
    return result;
}
std::string device_placements_json(const std::map<std::string, DevicePlacementProfile> &profiles) {
    std::ostringstream o;
    o << std::setprecision(17) << '{';
    bool comma = false;
    for (const auto &[device, p] : profiles) {
        if (comma)
            o << ',';
        comma = true;
        o << '"' << escape_json_string(device) << "\":{\"profile_id\":\""
          << escape_json_string(p.profile_id) << "\",\"peak_tflops\":" << p.peak_tflops
          << ",\"memory_bandwidth_GBps\":" << p.memory_bandwidth_GBps
          << ",\"copy_bandwidth_GBps\":" << p.copy_bandwidth_GBps
          << ",\"launch_overhead_ps\":" << p.launch_overhead_ps
          << ",\"device_memory_bytes\":" << p.device_memory_bytes;
        if (!p.schema_version.empty())
            o << ",\"schema_version\":\"" << escape_json_string(p.schema_version) << '"';
        if (!p.calibration_asset_id.empty())
            o << ",\"calibration_asset_id\":\"" << escape_json_string(p.calibration_asset_id) << '"';
        if (!p.claim_scope.empty())
            o << ",\"claim_scope\":\"" << escape_json_string(p.claim_scope) << '"';
        for (const auto &field : std::vector<std::pair<const char *, const std::string *>>{
                 {"lineage_id", &p.lineage_id}, {"source_mode", &p.source_mode},
                 {"generation_method", &p.generation_method},
                 {"calibration_level", &p.calibration_level}})
            if (!field.second->empty())
                o << ",\"" << field.first << "\":\"" << escape_json_string(*field.second) << '"';
        for (const auto &field : std::vector<std::pair<const char *, const std::vector<std::string> *>>{
                 {"observed_fields", &p.observed_fields}, {"inferred_fields", &p.inferred_fields}})
            if (!field.second->empty()) {
                o << ",\"" << field.first << "\":[";
                for (size_t i = 0; i < field.second->size(); ++i) {
                    if (i) o << ',';
                    o << '"' << escape_json_string(field.second->at(i)) << '"';
                }
                o << ']';
            }
        if (p.kv_capacity_bytes)
            o << ",\"kv_capacity_bytes\":" << p.kv_capacity_bytes;
        if (p.kernel_efficiency.enabled)
            o << ",\"kernel_efficiency\":" << kernel_efficiency_json(p.kernel_efficiency);
        o << '}';
    }
    o << '}';
    return o.str();
}
uint64_t placement_memory_bytes(const DenseExecutionProfile &p, const std::string &device) {
    const auto it = p.device_placements.find(device);
    return it == p.device_placements.end() ? p.device_memory_bytes : it->second.device_memory_bytes;
}
} // namespace TileSim::Core
