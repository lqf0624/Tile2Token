#include "Core/KernelExecution.h"
#include "Core/KernelWaveService.h"
#include "Core/TextSupport.h"
#include <algorithm>
#include <cmath>
#include <iomanip>
#include <limits>
#include <set>
#include <sstream>
#include <stdexcept>

namespace TileSim::Core {
namespace {
void need(bool ok, const char *why) {
    if (!ok)
        throw std::runtime_error(std::string("KERNEL_EXECUTION_INVALID: ") + why);
}
uint64_t exact(long double x) {
    need(std::isfinite(x) && x >= 0 && x <= 9007199254740991.L && std::floor(x) == x,
         "demand exceeds exact range");
    return static_cast<uint64_t>(x);
}
uint64_t ps(long double x) {
    return exact(std::ceil(x));
}
uint64_t ceil_div(uint64_t x, uint64_t y) {
    return x / y + (x % y != 0);
}
uint64_t bytes(const std::string &dtype) {
    if (dtype == "fp16" || dtype == "bf16")
        return 2;
    if (dtype == "fp32")
        return 4;
    throw std::runtime_error("KERNEL_EXECUTION_INVALID: unsupported dtype");
}
void fields(const JsonObject &o, const std::set<std::string> &names) {
    need(o.size() == names.size(), "complete explicit fields required");
    for (const auto &[key, value] : o) {
        (void)value;
        need(names.count(key) != 0, "unknown field");
    }
}
uint64_t integer(const JsonObject &o, const char *key) {
    need(o.at(key).is_number(), "integer field required");
    return exact(o.at(key).as_number());
}
std::string string(const JsonObject &o, const char *key) {
    need(o.at(key).is_string(), "string field required");
    return o.at(key).as_string();
}
void hardware(const KernelHardwareLimits &h) {
    need(!h.target_profile_id.empty() && h.compute_units > 0 && h.compute_units <= 1048576 &&
             h.threads_per_unit > 0 && h.threads_per_unit <= 65536 && h.blocks_per_unit > 0 &&
             h.blocks_per_unit <= 64 && h.shared_bytes_per_unit > 0 &&
             h.shared_bytes_per_unit <= 1048576 && h.registers_per_unit > 0 &&
             h.registers_per_unit <= 1048576 && h.threads_per_block > 0 &&
             h.threads_per_block <= 1024 && h.threads_per_block <= h.threads_per_unit,
         "invalid explicit hardware limits");
    (void)bytes(h.matrix_dtype);
}
} // namespace

void validate_kernel_strategy(const KernelStrategy &s) {
    need(!s.implementation_id.empty() && s.implementation_id.size() <= 512 &&
             s.source_reference.size() <= 2048 &&
             (s.source == "declared" || s.source == "compiler_metadata" ||
              s.source == "launch_observation") &&
             s.mapping == "output_tile_per_block",
         "missing implementation/source or unsupported CTA mapping");
    (void)bytes(s.dtype);
    need(s.accumulator_dtype == "fp32", "v1 requires fp32 accumulation");
    need(s.tile_m > 0 && s.tile_m <= 4096 && s.tile_n > 0 && s.tile_n <= 65536 && s.tile_k > 0 &&
             s.tile_k <= 65536 && s.threads > 0 && s.threads <= 1024 && s.threads % 32 == 0 &&
             s.pipeline_stages > 0 && s.pipeline_stages <= 16 && s.shared_bytes <= 1048576 &&
             s.registers_per_thread > 0 && s.registers_per_thread <= 255,
         "invalid Tile/CTA/pipeline/resource parameters");
    need(s.memory_policy == "reload_operands" || s.memory_policy == "wave_operand_reuse",
         "unsupported memory policy");
    need(s.source == "declared" || !s.source_reference.empty(),
         "compiler/launch metadata requires an evidence reference");
    need(s.launch_grid.empty() || (s.launch_grid.size() == 3 &&
                                   std::all_of(s.launch_grid.begin(), s.launch_grid.end(),
                                               [](uint64_t x) { return x > 0 && x <= 1048576; })),
         "invalid observed grid");
    need(s.source != "launch_observation" || !s.launch_grid.empty(),
         "observed mapping requires an actual grid");
}

void validate_kernel_execution(const KernelExecutionConfig &c) {
    if (c.operations.empty())
        return;
    hardware(c.hardware);
    const std::set<std::string> ops = {"norm_qkv", "attention_output", "norm_gate_up",
                                       "activation_down", "final_norm_lm_head"};
    for (const auto &[selector, selection] : c.operations) {
        const auto sep = selector.find('/');
        need(sep != std::string::npos &&
                 (selector.substr(0, sep) == "prefill" || selector.substr(0, sep) == "decode") &&
                 ops.count(selector.substr(sep + 1)),
             "unsupported operation selector");
        need(selection.view == "aggregate" || selection.view == "expanded", "unsupported view");
        validate_kernel_strategy(selection.strategy);
        const auto &s = selection.strategy;
        need(s.threads <= c.hardware.threads_per_block &&
                 s.shared_bytes <= c.hardware.shared_bytes_per_unit &&
                 s.threads * s.registers_per_thread <= c.hardware.registers_per_unit,
             "CTA cannot reside on declared hardware");
        need(selection.strategy.dtype == c.hardware.matrix_dtype,
             "matrix rate dtype differs from kernel input dtype");
    }
}

std::string layered_memory_json(const LayeredMemoryTiming &t) {
    std::ostringstream out;
    out << std::setprecision(17) << "{\"hardware_id\":\"" << escape_json_string(t.hardware_id)
        << "\",\"strategy_basis\":\"" << escape_json_string(t.strategy_basis)
        << "\",\"cache_state\":\"" << escape_json_string(t.cache_state) << "\",\"m\":" << t.m
        << ",\"n\":" << t.n << ",\"k\":" << t.k << ",\"batch_count\":" << t.batch_count
        << ",\"l2_to_hbm_bandwidth\":" << t.l2_to_hbm_bandwidth << ",\"waves\":[";
    for (size_t i = 0; i < t.waves.size(); ++i) {
        const auto &w = t.waves[i];
        if (i)
            out << ',';
        out << "{\"blocks\":" << w.blocks << ",\"l2_read\":" << w.l2_read
            << ",\"l2_write\":" << w.l2_write << ",\"hbm_read\":" << w.hbm_read
            << ",\"hbm_writeback\":" << w.hbm_writeback << '}';
    }
    return out.str() + "]}";
}

static std::string strategy_basis(const KernelStrategy &s) {
    validate_kernel_strategy(s);
    std::ostringstream o;
    o << "kernel-wave-v1/impl:" << s.implementation_id.size() << ':' << s.implementation_id << '/'
      << s.source << '/' << s.mapping << '/' << s.dtype << '/' << s.accumulator_dtype << "/tile"
      << s.tile_m << 'x' << s.tile_n << 'x' << s.tile_k << "/threads" << s.threads << "/stages"
      << s.pipeline_stages << "/smem" << s.shared_bytes << "/regs" << s.registers_per_thread << '/'
      << s.memory_policy;
    o << "/source:" << s.source_reference.size() << ':' << s.source_reference;
    for (auto dimension : s.launch_grid)
        o << "/grid:" << dimension;
    return o.str();
}

std::string kernel_strategy_identity(const KernelStrategy &s) {
    auto id = strategy_basis(s);
    if (s.layered_memory)
        id += "/layered:" + layered_memory_json(*s.layered_memory);
    return id;
}

uint64_t kernel_block_count(const KernelLaunchDescriptor &d) {
    validate_kernel_strategy(d.strategy);
    need(d.m > 0 && d.n > 0 && d.k > 0 && d.m <= 2097152 && d.n <= 1048576 && d.k <= 1048576 &&
             d.batch_count > 0 && d.batch_count <= 1048576 && !d.launch_id.empty() &&
             !d.source_kernel_key.empty() && !d.operation.empty() &&
             std::isfinite(d.scalar_flops) && d.scalar_flops >= 0,
         "invalid launch identity, shape or work");
    (void)exact(2.L * d.m * d.n * d.k * d.batch_count + d.scalar_flops);
    const auto n = exact(static_cast<long double>(ceil_div(d.m, d.strategy.tile_m)) *
                         ceil_div(d.n, d.strategy.tile_n) * d.batch_count);
    need(n <= 1000000, "CTA fragment budget exceeded");
    if (!d.strategy.launch_grid.empty())
        need(d.strategy.launch_grid == std::vector<uint64_t>{ceil_div(d.n, d.strategy.tile_n),
                                                             ceil_div(d.m, d.strategy.tile_m),
                                                             d.batch_count},
             "actual launch grid differs from declared output-to-CTA mapping");
    return n;
}

std::string kernel_launch_fingerprint(const KernelLaunchDescriptor &d) {
    std::ostringstream o;
    o << std::setprecision(17) << d.launch_id.size() << ':' << d.launch_id << '/'
      << d.source_kernel_key.size() << ':' << d.source_kernel_key << '/' << d.operation.size()
      << ':' << d.operation << '/' << kernel_strategy_identity(d.strategy) << '/' << d.m << '/'
      << d.n << '/' << d.k << '/' << d.batch_count << '/' << d.scalar_flops << '/'
      << d.allow_compute_memory_overlap;
    return o.str();
}

KernelBlockRegion kernel_block_region(const KernelLaunchDescriptor &d, uint64_t index) {
    need(index < kernel_block_count(d), "CTA index outside launch");
    const auto columns = ceil_div(d.n, d.strategy.tile_n);
    const auto per_matrix = ceil_div(d.m, d.strategy.tile_m) * columns;
    const auto row = (index % per_matrix / columns) * d.strategy.tile_m;
    const auto column = (index % columns) * d.strategy.tile_n;
    return {row, column, std::min(d.strategy.tile_m, d.m - row),
            std::min(d.strategy.tile_n, d.n - column), index / per_matrix};
}

KernelLaunchPlan model_kernel_launch(const KernelLaunchDescriptor &d, const KernelHardwareLimits &h,
                                     const KernelModelRates &r) {
    hardware(h);
    KernelLaunchPlan p;
    p.block_count = kernel_block_count(d);
    const auto &s = d.strategy;
    need(s.dtype == h.matrix_dtype && s.threads <= h.threads_per_block,
         "kernel is incompatible with hardware math/CTA profile");
    for (double rate : {r.matrix_tflops, r.scalar_tflops, r.memory_GBps})
        need(std::isfinite(rate) && rate > 0, "invalid rate");
    for (double efficiency : {r.compute_efficiency, r.memory_efficiency})
        need(std::isfinite(efficiency) && efficiency > 0 && efficiency <= 1, "invalid efficiency");
    p.resident_blocks_per_unit =
        std::min({h.blocks_per_unit, h.threads_per_unit / s.threads,
                  h.registers_per_unit / (s.threads * s.registers_per_thread)});
    if (s.shared_bytes)
        p.resident_blocks_per_unit =
            std::min(p.resident_blocks_per_unit, h.shared_bytes_per_unit / s.shared_bytes);
    need(p.resident_blocks_per_unit > 0, "CTA cannot reside on hardware");
    const auto slots =
        exact(static_cast<long double>(h.compute_units) * p.resident_blocks_per_unit);
    const auto *layered = s.layered_memory.get();
    if (layered) {
        need(layered->hardware_id == h.target_profile_id &&
                 layered->strategy_basis == strategy_basis(s) && layered->m == d.m &&
                 layered->n == d.n && layered->k == d.k && layered->batch_count == d.batch_count &&
                 layered->waves.size() == ceil_div(p.block_count, slots),
             "traffic does not match launch or wave geometry");
        need(std::isfinite(layered->l2_to_hbm_bandwidth) && layered->l2_to_hbm_bandwidth > 0 &&
                 (layered->cache_state == "cold" || layered->cache_state == "warm"),
             "invalid layered timing contract");
    }
    const auto input_bytes = bytes(s.dtype);
    const auto iterations = ceil_div(d.k, s.tile_k);
    // Work and rates are for the declared precision; tails retain masked padded compute.
    const long double block_work = 2.L * s.tile_m * s.tile_n * s.tile_k * iterations;
    const auto scalar_compute = ps(d.scalar_flops / (r.scalar_tflops * r.compute_efficiency));
    const auto scalar_bytes =
        d.scalar_flops > 0 ? exact(2.L * d.m * d.k * d.batch_count * input_bytes) : 0;
    const auto scalar_memory =
        ps(static_cast<long double>(scalar_bytes) * 1000 / (r.memory_GBps * r.memory_efficiency));
    uint64_t clock = exact(static_cast<long double>(r.launch_ps) + scalar_compute + scalar_memory);
    p.compute_ps = scalar_compute;
    p.memory_ps = scalar_memory;
    p.modeled_memory_bytes = scalar_bytes;
    for (uint64_t first = 0; first < p.block_count; first += slots) {
        const auto count = std::min(slots, p.block_count - first);
        // Round-robin assignment shares an SM only among its active CTAs. Unused
        // residency slots must not divide a lone CTA's available compute rate.
        const long double block_compute = block_work * h.compute_units *
                                          ceil_div(count, h.compute_units) /
                                          (r.matrix_tflops * r.compute_efficiency);
        long double input = 0, output = 0;
        std::set<std::pair<uint64_t, uint64_t>> row_regions, column_regions;
        for (uint64_t i = first; i < first + count; ++i) {
            const auto b = kernel_block_region(d, i);
            output += static_cast<long double>(b.rows) * b.columns * input_bytes;
            if (s.memory_policy == "reload_operands") {
                input += static_cast<long double>(b.rows + b.columns) * d.k * input_bytes;
            } else {
                if (row_regions.emplace(b.batch, b.row).second)
                    input += static_cast<long double>(b.rows) * d.k * input_bytes;
                if (column_regions.emplace(b.batch, b.column).second)
                    input += static_cast<long double>(b.columns) * d.k * input_bytes;
            }
        }
        const auto saturation =
            r.memory_saturation_blocks ? r.memory_saturation_blocks : h.compute_units;
        const long double memory_rate = r.memory_GBps * r.memory_efficiency *
                                        std::min(1.L, static_cast<long double>(count) / saturation);
        long double load = input * 1000 / memory_rate;
        long double store = output * 1000 / memory_rate;
        if (layered) {
            const auto &traffic = layered->waves[p.waves.size()];
            need(traffic.blocks == count, "traffic bound to different wave");
            load = layered_transfer_ps(traffic.l2_read, traffic.hbm_read, memory_rate,
                                       layered->l2_to_hbm_bandwidth);
            store = layered_transfer_ps(traffic.l2_write, traffic.hbm_writeback, memory_rate,
                                        layered->l2_to_hbm_bandwidth);
            // Report bytes at the L2 interface; do not sum the same transfer across levels.
            input = traffic.l2_read;
            output = traffic.l2_write;
        }
        // A synchronized wave approximation: pipeline prologue, steady state, drain.
        const auto service =
            kernel_wave_service_ps(block_compute, load, store, iterations,
                                   s.pipeline_stages > 1 && d.allow_compute_memory_overlap);
        const auto compute = ps(block_compute), memory = ps(load + store);
        const auto begin = first == 0 ? 0 : clock;
        clock = exact(static_cast<long double>(clock) + std::max<uint64_t>(1, ps(service)));
        // Include one launch/prelude in wave zero; every CTA shares that same interval.
        p.waves.push_back(
            {first, count, begin, clock,
             exact(static_cast<long double>(compute) + (first == 0 ? scalar_compute : 0)),
             exact(static_cast<long double>(memory) + (first == 0 ? scalar_memory : 0))});
        p.compute_ps = exact(static_cast<long double>(p.compute_ps) + compute);
        p.memory_ps = exact(static_cast<long double>(p.memory_ps) + memory);
        p.modeled_memory_bytes =
            exact(static_cast<long double>(p.modeled_memory_bytes) + input + output);
    }
    p.duration_ps = clock;
    p.identity = d.source_kernel_key + '/' + kernel_strategy_identity(s);
    p.descriptor_fingerprint = kernel_launch_fingerprint(d);
    return p;
}

KernelHardwareLimits parse_kernel_hardware(const JsonObject &h) {
    fields(h,
           {"target_profile_id", "matrix_dtype", "compute_units", "threads_per_unit",
            "blocks_per_unit", "shared_bytes_per_unit", "registers_per_unit", "threads_per_block"});
    return {string(h, "target_profile_id"),   string(h, "matrix_dtype"),
            integer(h, "compute_units"),      integer(h, "threads_per_unit"),
            integer(h, "blocks_per_unit"),    integer(h, "shared_bytes_per_unit"),
            integer(h, "registers_per_unit"), integer(h, "threads_per_block")};
}

KernelStrategy parse_kernel_strategy(const JsonObject &s) {
    std::set<std::string> names = {"implementation_id",
                                   "source",
                                   "dtype",
                                   "accumulator_dtype",
                                   "memory_policy",
                                   "mapping",
                                   "tile_m",
                                   "tile_n",
                                   "tile_k",
                                   "threads",
                                   "pipeline_stages",
                                   "shared_bytes",
                                   "registers_per_thread"};
    if (s.count("source_reference"))
        names.insert("source_reference");
    if (s.count("launch_grid"))
        names.insert("launch_grid");
    if (s.count("layered_memory"))
        names.insert("layered_memory");
    fields(s, names);
    KernelStrategy strategy{string(s, "implementation_id"),
                            string(s, "source"),
                            string(s, "dtype"),
                            string(s, "accumulator_dtype"),
                            string(s, "memory_policy"),
                            string(s, "mapping"),
                            integer(s, "tile_m"),
                            integer(s, "tile_n"),
                            integer(s, "tile_k"),
                            integer(s, "threads"),
                            integer(s, "pipeline_stages"),
                            integer(s, "shared_bytes"),
                            integer(s, "registers_per_thread")};
    if (s.count("source_reference"))
        strategy.source_reference = string(s, "source_reference");
    if (s.count("launch_grid")) {
        need(s.at("launch_grid").is_array(), "grid array required");
        for (const auto &v : s.at("launch_grid").as_array()) {
            need(v.is_number(), "grid dimensions must be integers");
            strategy.launch_grid.push_back(exact(v.as_number()));
        }
    }
    if (s.count("layered_memory")) {
        const auto &v = s.at("layered_memory").as_object();
        fields(v, {"hardware_id", "strategy_basis", "cache_state", "m", "n", "k", "batch_count",
                   "l2_to_hbm_bandwidth", "waves"});
        auto t = std::make_shared<LayeredMemoryTiming>();
        t->hardware_id = string(v, "hardware_id");
        t->strategy_basis = string(v, "strategy_basis");
        t->cache_state = string(v, "cache_state");
        t->m = integer(v, "m");
        t->n = integer(v, "n");
        t->k = integer(v, "k");
        t->batch_count = integer(v, "batch_count");
        t->l2_to_hbm_bandwidth = v.at("l2_to_hbm_bandwidth").as_number();
        for (const auto &wave : v.at("waves").as_array()) {
            const auto &w = wave.as_object();
            fields(w, {"blocks", "l2_read", "l2_write", "hbm_read", "hbm_writeback"});
            t->waves.push_back({integer(w, "blocks"), integer(w, "l2_read"), integer(w, "l2_write"),
                                integer(w, "hbm_read"), integer(w, "hbm_writeback")});
        }
        strategy.layered_memory = std::move(t);
    }
    return strategy;
}

KernelExecutionConfig parse_kernel_execution(const JsonObject &o) {
    KernelExecutionConfig c;
    std::set<std::string> keys{"schema_version", "hardware", "operations"};
    if (auto it = o.find("layered_memory_timing_enabled"); it != o.end()) {
        keys.insert(it->first);
        need(it->second.is_bool(), "layered_memory_timing_enabled must be a boolean");
        c.layered_memory_timing_enabled = it->second.as_bool();
    }
    fields(o, keys);
    need(string(o, "schema_version") == "tilesim.kernel_execution.v1", "unsupported schema");
    need(o.at("hardware").is_object() && o.at("operations").is_object(), "objects required");
    const auto &h = o.at("hardware").as_object();
    c.hardware = parse_kernel_hardware(h);
    need(!o.at("operations").as_object().empty(), "operations required");
    for (const auto &[key, value] : o.at("operations").as_object()) {
        need(value.is_object(), "selection object required");
        const auto &v = value.as_object();
        fields(v, {"view", "strategy"});
        need(v.at("strategy").is_object(), "strategy object required");
        const auto &s = v.at("strategy").as_object();
        auto strategy = parse_kernel_strategy(s);
        c.operations.emplace(key, KernelExecutionSelection{string(v, "view"), std::move(strategy)});
    }
    validate_kernel_execution(c);
    return c;
}

std::string kernel_execution_json(const KernelExecutionConfig &c) {
    validate_kernel_execution(c);
    const auto &h = c.hardware;
    std::ostringstream o;
    o << "{\"schema_version\":\"tilesim.kernel_execution.v1\"";
    if (c.layered_memory_timing_enabled)
        o << ",\"layered_memory_timing_enabled\":true";
    o << ",\"hardware\":{\"target_profile_id\":\""
      << escape_json_string(h.target_profile_id) << "\",\"matrix_dtype\":\"" << h.matrix_dtype
      << "\",\"compute_units\":" << h.compute_units
      << ",\"threads_per_unit\":" << h.threads_per_unit
      << ",\"blocks_per_unit\":" << h.blocks_per_unit
      << ",\"shared_bytes_per_unit\":" << h.shared_bytes_per_unit
      << ",\"registers_per_unit\":" << h.registers_per_unit
      << ",\"threads_per_block\":" << h.threads_per_block << "},\"operations\":{";
    bool first = true;
    for (const auto &[key, selection] : c.operations) {
        if (!first)
            o << ',';
        first = false;
        const auto &s = selection.strategy;
        o << '"' << escape_json_string(key) << "\":{\"view\":\"" << selection.view
          << "\",\"strategy\":{\"implementation_id\":\"" << escape_json_string(s.implementation_id)
          << "\",\"source\":\"" << s.source << "\",\"dtype\":\"" << s.dtype
          << "\",\"accumulator_dtype\":\"" << s.accumulator_dtype << "\",\"memory_policy\":\""
          << s.memory_policy << "\",\"mapping\":\"" << s.mapping << "\",\"tile_m\":" << s.tile_m
          << ",\"tile_n\":" << s.tile_n << ",\"tile_k\":" << s.tile_k
          << ",\"threads\":" << s.threads << ",\"pipeline_stages\":" << s.pipeline_stages
          << ",\"shared_bytes\":" << s.shared_bytes
          << ",\"registers_per_thread\":" << s.registers_per_thread;
        if (!s.source_reference.empty())
            o << ",\"source_reference\":\"" << escape_json_string(s.source_reference) << '"';
        if (!s.launch_grid.empty())
            o << ",\"launch_grid\":[" << s.launch_grid[0] << ',' << s.launch_grid[1] << ','
              << s.launch_grid[2] << ']';
        if (s.layered_memory)
            o << ",\"layered_memory\":" << layered_memory_json(*s.layered_memory);
        o << "}}";
    }
    o << "}}";
    return o.str();
}
} // namespace TileSim::Core
