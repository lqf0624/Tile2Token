#include "Core/KernelEfficiency.h"
#include "Core/TextSupport.h"
#include <cmath>
#include <iomanip>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
namespace TileSim::Core {
namespace {
void need(bool b) {
    if (!b)
        throw std::runtime_error("KERNEL_EFFICIENCY_INVALID");
}
void keys(const JsonObject &o, const std::set<std::string> &allowed) {
    for (const auto &v : o)
        need(allowed.count(v.first) != 0);
}
double number(const JsonObject &o, const char *k) {
    const auto it = o.find(k);
    need(it != o.end() && it->second.is_number());
    const double v = it->second.as_number();
    need(std::isfinite(v));
    return v;
}
uint64_t integer(const JsonObject &o, const char *k) {
    const double v = number(o, k);
    need(v >= 1 && v <= 1048576 && std::floor(v) == v);
    return static_cast<uint64_t>(v);
}
} // namespace
std::string kernel_efficiency_basis(const KernelEfficiencyConfig &c) {
    std::ostringstream o;
    o << "portable-kernel-v3:" << std::setprecision(17) << c.compute_units << ':' << c.scalar_tflops
      << ':' << c.compute_efficiency << ':' << c.memory_efficiency << ':' << c.tile_m << ':'
      << c.tile_n << ':' << c.tile_k << ':' << c.attention_tile_q;
    if (c.memory_saturation_blocks)
        o << ":memory-saturation:" << c.memory_saturation_blocks;
    for (const auto &[key, f] : c.kernel_factors)
        o << ":" << key << ":" << f.compute << ":" << f.memory;
    for (const auto &[key, rows] : c.gemv_max_rows_by_operation)
        o << ":gemv:" << key << ":" << rows;
    for (const auto &[key, blocks] : c.memory_saturation_blocks_by_family)
        o << ":family-memory-saturation:" << key << ':' << blocks;
    for (const auto &[key, ps] : c.launch_overhead_ps_by_family)
        o << ":family-launch:" << key << ':' << ps;
    if (c.decode_weight_columns)
        o << ":decode-weight-columns-v1";
    return o.str();
}
void validate_kernel_efficiency(const KernelEfficiencyConfig &c) {
    if (!c.enabled) {
        need(!c.decode_weight_columns && c.curves.empty() && c.memory_saturation_blocks_by_family.empty() &&
             c.launch_overhead_ps_by_family.empty());
        return;
    }
    need(c.compute_units > 0 && c.compute_units <= 1048576 && std::isfinite(c.scalar_tflops) &&
         c.scalar_tflops > 0 && c.scalar_tflops <= 1e6);
    for (double e : {c.compute_efficiency, c.memory_efficiency})
        need(std::isfinite(e) && e > 0 && e <= 1);
    for (uint64_t t : {c.tile_m, c.tile_n, c.tile_k, c.attention_tile_q})
        need(t > 0 && t <= 1048576);
    need(c.memory_saturation_blocks <= 1048576);
    const std::set<std::string> configured_families = {"matmul", "moe_grouped_matmul", "elementwise",
        "attention_prefill", "attention_decode", "attention_splitkv_partial", "attention_splitkv_combine"};
    for (const auto &[key, blocks] : c.memory_saturation_blocks_by_family)
        need(configured_families.count(key) && blocks > 0 && blocks <= 1048576);
    for (const auto &[key, ps] : c.launch_overhead_ps_by_family)
        need(configured_families.count(key) && ps > 0 && ps <= 1000000000000ULL);
    for (const auto &[key, f] : c.kernel_factors) {
        need(configured_families.count(key) || std::set<std::string>{
                                   "attention", "embedding", "norm_qkv", "attention_output",
                                   "norm_gate_up", "activation_down", "final_norm_lm_head",
                                   "sampling"}
                 .count(key) != 0);
        for (double e : {f.compute, f.memory})
            need(std::isfinite(e) && e > 0 && e <= 1);
    }
    for (const auto &[key, rows] : c.gemv_max_rows_by_operation) {
        need(std::set<std::string>{"norm_qkv", "attention_output", "norm_gate_up",
                                   "activation_down", "final_norm_lm_head"}.count(key) != 0);
        need(rows <= 4);
    }
    std::map<std::string, std::vector<std::pair<uint64_t, uint64_t>>> intervals;
    if (!c.curves.empty())
        need(c.calibration_basis == kernel_efficiency_basis(c) && c.target_launch_ps > 0 &&
             c.target_launch_ps <= 1000000000000ULL && !c.target_profile_id.empty() &&
             std::isfinite(c.target_peak_tflops) && c.target_peak_tflops > 0 &&
             std::isfinite(c.target_memory_GBps) && c.target_memory_GBps > 0);
    for (const auto &curve : c.curves) {
        need(!curve.key.empty() && !curve.source.empty() && !curve.points.empty());
        uint64_t previous = 0;
        for (const auto &p : curve.points) {
            need(p.size > previous && p.size <= 1048576 && std::isfinite(p.service_scale) &&
                 p.service_scale > 0 && p.service_scale <= 1e6 &&
                 std::isfinite(p.reference_service_ps) && p.reference_service_ps > 0 &&
                 p.reference_service_ps <= 1e18);
            previous = p.size;
        }
        const auto first = curve.points.front().size;
        const auto last = curve.points.back().size;
        for (const auto &[lo, hi] : intervals[curve.key])
            need(last < lo || first > hi);
        intervals[curve.key].push_back({first, last});
    }
}
KernelEfficiencyConfig parse_kernel_efficiency(const JsonObject &o) {
    keys(o, {"schema_version", "compute_units", "scalar_tflops", "compute_efficiency",
             "memory_efficiency", "tile_m", "tile_n", "tile_k", "attention_tile_q",
             "target_profile_id", "target_peak_tflops", "target_memory_GBps", "curves",
             "calibration_basis", "target_launch_ps", "kernel_factors",
             "gemv_max_rows_by_operation", "memory_saturation_blocks",
             "memory_saturation_blocks_by_family", "launch_overhead_ps_by_family", "decode_weight_stream"});
    need(get_string(o, "schema_version") == "tilesim.kernel_efficiency.v1");
    KernelEfficiencyConfig c;
    c.enabled = true;
    if (o.count("decode_weight_stream")) {
        need(get_string(o, "decode_weight_stream") == "independent_columns.v1");
        c.decode_weight_columns = true;
    }
    c.compute_units = integer(o, "compute_units");
    c.scalar_tflops = number(o, "scalar_tflops");
    c.compute_efficiency = number(o, "compute_efficiency");
    c.memory_efficiency = number(o, "memory_efficiency");
    c.tile_m = integer(o, "tile_m");
    c.tile_n = integer(o, "tile_n");
    c.tile_k = integer(o, "tile_k");
    c.attention_tile_q = integer(o, "attention_tile_q");
    if (o.count("memory_saturation_blocks")) {
        const double blocks = number(o, "memory_saturation_blocks");
        need(blocks >= 0 && blocks <= 1048576 && std::floor(blocks) == blocks);
        c.memory_saturation_blocks = static_cast<uint64_t>(blocks);
    }
    for (const auto &[name, destination] : {std::pair<const char *, std::map<std::string, uint64_t> *>{
             "memory_saturation_blocks_by_family", &c.memory_saturation_blocks_by_family},
             {"launch_overhead_ps_by_family", &c.launch_overhead_ps_by_family}}) {
        if (!o.count(name)) continue;
        const auto &families = o.at(name).as_object();
        for (const auto &[family, value] : families) {
            const auto v = value.as_number();
            need(std::isfinite(v) && v > 0 && v <= 1e12 && std::floor(v) == v);
            destination->emplace(family, static_cast<uint64_t>(v));
        }
    }
    if (o.count("kernel_factors")) {
        need(o.at("kernel_factors").is_object());
        for (const auto &[key, value] : o.at("kernel_factors").as_object()) {
            need(value.is_object());
            keys(value.as_object(), {"compute", "memory"});
            c.kernel_factors[key] = {number(value.as_object(), "compute"),
                                     number(value.as_object(), "memory")};
        }
    }
    if (o.count("gemv_max_rows_by_operation")) {
        need(o.at("gemv_max_rows_by_operation").is_object());
        for (const auto &[key, value] : o.at("gemv_max_rows_by_operation").as_object()) {
            need(value.is_number());
            const double rows = value.as_number();
            need(std::isfinite(rows) && rows >= 0 && rows <= 4 && std::floor(rows) == rows);
            c.gemv_max_rows_by_operation[key] = static_cast<uint64_t>(rows);
        }
    }
    const auto it = o.find("curves");
    if (it != o.end()) {
        need(it->second.is_array());
        for (const auto &v : it->second.as_array()) {
            need(v.is_object());
            const auto &r = v.as_object();
            keys(r, {"key", "source", "points"});
            KernelEfficiencyCurve curve;
            curve.key = get_string(r, "key");
            curve.source = get_string(r, "source");
            const auto pi = r.find("points");
            need(pi != r.end() && pi->second.is_array());
            for (const auto &p : pi->second.as_array()) {
                need(p.is_object());
                keys(p.as_object(), {"size", "service_scale", "reference_service_ps"});
                curve.points.push_back({integer(p.as_object(), "size"),
                                        number(p.as_object(), "service_scale"),
                                        number(p.as_object(), "reference_service_ps")});
            }
            c.curves.push_back(std::move(curve));
        }
    }
    c.target_profile_id = get_string(o, "target_profile_id");
    c.calibration_basis = get_string(o, "calibration_basis");
    if (o.count("target_launch_ps")) {
        const double v = number(o, "target_launch_ps");
        need(v >= 0 && v <= 1e12 && std::floor(v) == v);
        c.target_launch_ps = static_cast<uint64_t>(v);
    }
    if (o.count("target_peak_tflops"))
        c.target_peak_tflops = number(o, "target_peak_tflops");
    if (o.count("target_memory_GBps"))
        c.target_memory_GBps = number(o, "target_memory_GBps");
    validate_kernel_efficiency(c);
    return c;
}
std::string kernel_efficiency_json(const KernelEfficiencyConfig &c) {
    validate_kernel_efficiency(c);
    std::ostringstream o;
    o << std::setprecision(17);
    o << "{\"schema_version\":\"tilesim.kernel_efficiency.v1\",\"compute_units\":"
      << c.compute_units << ",\"scalar_tflops\":" << c.scalar_tflops
      << ",\"compute_efficiency\":" << c.compute_efficiency
      << ",\"memory_efficiency\":" << c.memory_efficiency << ",\"tile_m\":" << c.tile_m
      << ",\"tile_n\":" << c.tile_n << ",\"tile_k\":" << c.tile_k
      << ",\"attention_tile_q\":" << c.attention_tile_q
      << (c.decode_weight_columns ? ",\"decode_weight_stream\":\"independent_columns.v1\"" : "")
      << ",\"memory_saturation_blocks\":" << c.memory_saturation_blocks
      << ",\"calibration_basis\":\""
      << escape_json_string(c.calibration_basis) << "\",\"target_launch_ps\":" << c.target_launch_ps
      << ",\"target_profile_id\":\"" << escape_json_string(c.target_profile_id)
      << "\",\"target_peak_tflops\":" << c.target_peak_tflops
      << ",\"target_memory_GBps\":" << c.target_memory_GBps << ",\"curves\":[";
    bool first = true;
    for (const auto &r : c.curves) {
        if (!first)
            o << ',';
        first = false;
        o << "{\"key\":\"" << escape_json_string(r.key) << "\",\"source\":\""
          << escape_json_string(r.source) << "\",\"points\":[";
        bool fp = true;
        for (const auto &p : r.points) {
            if (!fp)
                o << ',';
            fp = false;
            o << "{\"size\":" << p.size << ",\"service_scale\":" << p.service_scale
              << ",\"reference_service_ps\":" << p.reference_service_ps << '}';
        }
        o << "]}";
    }
    o << "],\"kernel_factors\":{";
    first = true;
    for (const auto &[key, f] : c.kernel_factors) {
        if (!first)
            o << ',';
        first = false;
        o << '"' << escape_json_string(key) << "\":{\"compute\":" << f.compute
          << ",\"memory\":" << f.memory << '}';
    }
    o << "},\"gemv_max_rows_by_operation\":{";
    first = true;
    for (const auto &[key, rows] : c.gemv_max_rows_by_operation) {
        if (!first)
            o << ',';
        first = false;
        o << '"' << escape_json_string(key) << "\":" << rows;
    }
    o << '}';
    for (const auto &[name, fields] : {std::pair<const char *, const std::map<std::string, uint64_t> *>{
             "memory_saturation_blocks_by_family", &c.memory_saturation_blocks_by_family},
             {"launch_overhead_ps_by_family", &c.launch_overhead_ps_by_family}}) {
        if (fields->empty()) continue;
        o << ",\"" << name << "\":{";
        first = true;
        for (const auto &[family, value] : *fields) {
            if (!first) o << ',';
            first = false;
            o << '"' << escape_json_string(family) << "\":" << value;
        }
        o << '}';
    }
    o << '}';
    return o.str();
}
} // namespace TileSim::Core
