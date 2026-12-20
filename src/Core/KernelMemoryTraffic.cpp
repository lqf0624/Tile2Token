#include "Core/KernelMemoryTraffic.h"
#include "Core/TextSupport.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <list>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

namespace TileSim::Core {
namespace {
using U = uint64_t;
void require(bool ok, const char *msg) {
    if (!ok)
        throw std::runtime_error(std::string("KERNEL_MEMORY_INVALID: ") + msg);
}
U integer(const JsonValue &v, U max = (1ULL << 52)) {
    const double n = v.as_number();
    require(n >= 0 && n <= static_cast<double>(max) && std::floor(n) == n, "integer out of range");
    return static_cast<U>(n);
}
struct Matrix {
    U base, stride, rows, cols;
    U address(U r, U c, U elem) const {
        return base + (r * stride + c) * elem;
    }
};
struct Lane {
    U row, col, elements;
};
struct Instruction {
    size_t matrix;
    bool uses_l1;
    std::vector<Lane> lanes;
};
using Program = std::vector<Instruction>;
Program program(const JsonArray &groups, const std::array<std::pair<U, U>, 3> &shape, U warp,
                bool declared_bypass) {
    Program p;
    bool has_store = false;
    std::array<std::unordered_set<U>, 3> covered;
    for (const auto &g : groups) {
        const auto &o = g.as_object();
        auto name = o.at("operand").as_string();
        require(name == "A" || name == "B" || name == "C", "unknown operand");
        require(!has_store || name == "C", "list K-step loads before epilogue stores");
        has_store = name == "C";
        size_t id = name[0] - 'A';
        const auto &lanes = o.at("lanes").as_array();
        require(!lanes.empty() && lanes.size() <= warp, "one instruction must describe one warp");
        bool uses_l1 = false;
        if (o.count("ptx_opcode")) {
            const auto &opcode = o.at("ptx_opcode").as_string();
            // Match entire supported mnemonics. Unknown cache operators and
            // special paths (e.g. ld.global.nc or TMA) need different models.
            static const std::regex load(
                R"(ld\.global(?:\.(ca|cg))?(?:\.v[24])?\.[busf](?:8|16|32|64))");
            static const std::regex store(
                R"(st\.global(?:\.wb)?(?:\.v[24])?\.[busf](?:8|16|32|64))");
            std::smatch match;
            if (id == 2) {
                require(std::regex_match(opcode, store), "unsupported PTX store");
            } else if (opcode == "cp.async.ca.shared.global" ||
                       opcode == "cp.async.cg.shared.global") {
                uses_l1 = opcode == "cp.async.ca.shared.global";
            } else {
                require(std::regex_match(opcode, match, load), "unsupported PTX load");
                uses_l1 = match[1].str() != "cg";
            }
            require(!declared_bypass || !uses_l1, "explicit bypass conflicts with PTX opcode");
        } else {
            require(declared_bypass, "per-instruction path requires ptx_opcode");
        }
        Instruction inst{id, uses_l1, {}};
        auto [rows, cols] = shape[id];
        for (const auto &v : lanes) {
            const auto &a = v.as_array();
            require(a.size() == 3, "lane must be [row,col,contiguous_elements]");
            Lane l{integer(a[0]), integer(a[1]), integer(a[2])};
            require(l.elements && l.row < rows && l.col < cols && l.elements <= cols - l.col,
                    "lane outside nominal tile");
            inst.lanes.push_back(l);
            for (U i = 0; i < l.elements; ++i)
                covered[id].insert(l.row * cols + l.col + i);
        }
        p.push_back(std::move(inst));
    }
    for (size_t i = 0; i < 3; ++i)
        require(covered[i].size() == shape[i].first * shape[i].second,
                "incomplete operand lane coverage");
    return p;
}
struct Counts {
    U reads = 0, writes = 0, fills = 0, writebacks = 0, merged = 0;
    U l1_hits = 0, l1_merged = 0, l1_forwarded = 0, bypass = 0;
};
struct Transaction {
    U sector;
    uint32_t sm;
    bool write, last, uses_l1;
};
// One LRU entry per sector. A write allocates a dirty sector without a read-for-ownership.
class Cache {
    using List = std::list<std::pair<U, bool>>;
    U capacity;
    List recent;
    std::unordered_map<U, List::iterator> index;

  public:
    explicit Cache(U sectors) : capacity(sectors) {}
    bool touch(U key, bool write) {
        const auto it = index.find(key);
        if (it == index.end())
            return false;
        it->second->second |= write;
        recent.splice(recent.begin(), recent, it->second);
        return true;
    }
    void allocate(U key, bool write, Counts &c) {
        if (recent.size() == capacity) {
            const auto [old, dirty] = recent.back();
            if (dirty)
                ++c.writebacks;
            index.erase(old);
            recent.pop_back();
        }
        recent.emplace_front(key, write);
        index.emplace(key, recent.begin());
    }
    void store(U key, Counts &c) {
        ++c.writes;
        if (!touch(key, true))
            allocate(key, true, c);
    }
    Counts replay(const std::vector<Transaction> &stream, U window, U sm_count, U l1_sectors,
                  const std::vector<size_t> &wave_ends = {},
                  std::vector<Counts> *wave_counts = nullptr) {
        Counts c;
        std::unordered_set<U> pending;
        std::vector<U> fill_order;
        // Begin each launch with cold private caches; shared L2 survives launches.
        std::vector<Cache> l1;
        if (l1_sectors) {
            l1.reserve(sm_count);
            for (U sm = 0; sm < sm_count; ++sm)
                l1.emplace_back(l1_sectors);
        }
        using LocalKey = std::pair<uint32_t, U>;
        std::set<LocalKey> local_pending;
        std::vector<LocalKey> local_fill_order;
        U issued = 0;
        auto complete = [&]() {
            for (U key : fill_order)
                allocate(key, false, c);
            for (auto [sm, sector] : local_fill_order)
                l1[sm].allocate(sector, false, c);
            local_pending.clear();
            local_fill_order.clear();
            fill_order.clear();
            pending.clear();
            issued = 0;
        };
        size_t position = 0;
        for (const auto &t : stream) {
            if (t.write) {
                if (issued || !pending.empty())
                    complete();
                store(t.sector, c);
            } else {
                bool forward = true;
                if (!t.uses_l1) {
                    ++c.bypass;
                } else if (l1[t.sm].touch(t.sector, false)) {
                    ++c.l1_hits;
                    forward = false;
                } else if (!local_pending.emplace(t.sm, t.sector).second) {
                    ++c.l1_merged;
                    forward = false;
                } else {
                    ++c.l1_forwarded;
                    local_fill_order.emplace_back(t.sm, t.sector);
                }
                if (forward)
                    ++c.reads;
                if (forward && !touch(t.sector, false)) {
                    if (pending.insert(t.sector).second) {
                        fill_order.push_back(t.sector);
                        ++c.fills;
                    } else
                        ++c.merged;
                }
                if (t.last && ++issued == window)
                    complete();
            }
            ++position;
            if (wave_counts && position == wave_ends.at(wave_counts->size())) {
                require((window == 1 || t.write) && pending.empty(),
                        "wave timing requires a drained store boundary");
                wave_counts->push_back(c);
            }
        }
        complete();
        return c;
    }
};
std::string counts(const Counts &c, U sector) {
    std::ostringstream o;
    o << "{\"l2_read_request_bytes\":" << c.reads * sector
      << ",\"l2_write_request_bytes\":" << c.writes * sector
      << ",\"hbm_demand_read_bytes\":" << c.fills * sector
      << ",\"hbm_dirty_eviction_bytes\":" << c.writebacks * sector
      << ",\"l1_read_hit_sectors\":" << c.l1_hits
      << ",\"l1_merged_pending_sectors\":" << c.l1_merged
      << ",\"l1_miss_forwarded_to_l2_sectors\":" << c.l1_forwarded
      << ",\"l1_bypass_read_sectors\":" << c.bypass
      << ",\"merged_pending_read_sectors\":" << c.merged << "}";
    return o.str();
}
} // namespace

std::string kernel_memory_traffic_json(const KernelLaunchDescriptor &d,
                                       const KernelLaunchPlan &plan,
                                       const KernelHardwareLimits &hardware,
                                       const JsonObject &profiles, const JsonObject &s,
                                       const KernelModelRates *rates) {
    const auto &hardware_id = hardware.target_profile_id;
    const auto found = profiles.find(hardware_id);
    if (hardware_id.empty() || found == profiles.end())
        return R"({"status":"disabled_no_matching_hardware"})";
    const auto &h = found->second.as_object();
    const U sector = integer(h.at("sector_bytes"), 4096),
            capacity = integer(h.at("l2_capacity_bytes"));
    const U warp = integer(h.at("warp_lanes"), 128);
    require(sector && !(sector & (sector - 1)) && warp && capacity >= sector &&
                capacity % sector == 0,
            "invalid sector size, capacity or warp width");
    require(d.batch_count == 1 && d.scalar_flops == 0,
            "only single row-major GEMM without scalar prelude");
    require(plan.block_count == kernel_block_count(d) &&
                plan.descriptor_fingerprint == kernel_launch_fingerprint(d),
            "launch plan does not match descriptor");
    const auto &t = d.strategy;
    const U elem = t.dtype == "fp32" ? 4 : 2;
    const std::array<std::pair<U, U>, 3> dims = {{{d.m, d.k}, {d.k, d.n}, {d.m, d.n}}};
    std::array<Matrix, 3> m;
    const auto &layouts = s.at("matrices").as_object();
    for (size_t i = 0; i < 3; ++i) {
        const auto &v = layouts.at(std::string(1, static_cast<char>('A' + i))).as_object();
        const auto [rows, cols] = dims[i];
        m[i] = {integer(v.at("base")), integer(v.at("stride_elements")), rows, cols};
        require(m[i].stride >= cols && m[i].stride <= ((1ULL << 53) - m[i].base) / elem / rows,
                "unsupported matrix span");
        for (size_t j = 0; j < i; ++j)
            require(m[i].base >= m[j].address(m[j].rows - 1, m[j].cols, elem) ||
                        m[j].base >= m[i].address(rows - 1, cols, elem),
                    "overlapping allocations");
    }
    // This analytical path enumerates sectors. Reject very large jobs before
    // materializing their request stream; the ordinary wave timing path is unaffected.
    const bool detailed = s.count("instructions") != 0;
    const U tile_columns = (d.n + t.tile_n - 1) / t.tile_n;
    const U tile_rows = (d.m + t.tile_m - 1) / t.tile_m;
    const long double logical_input =
        static_cast<long double>(d.k) * elem *
        (static_cast<long double>(d.m) * tile_columns + static_cast<long double>(d.n) * tile_rows);
    require(logical_input <= (1ULL << 30), "footprint exceeds enumerator budget");
    const bool timed = s.count("timing_l2_to_hbm_bandwidth") != 0;
    require(!timed || (detailed && rates && !d.strategy.layered_memory),
            "timing export requires fresh instruction replay");
    Program inst;
    U l1_bytes = 0;
    if (detailed) {
        const auto path = s.count("path") ? s.at("path").as_string() : "ptx";
        const bool declared_bypass = path == "global_l2_bypass_l1";
        require(declared_bypass || path == "ptx", "unsupported instruction path");
        inst = program(s.at("instructions").as_array(),
                       {{{t.tile_m, t.tile_k}, {t.tile_k, t.tile_n}, {t.tile_m, t.tile_n}}}, warp,
                       declared_bypass);
        if (std::any_of(inst.begin(), inst.end(),
                        [](const Instruction &op) { return op.uses_l1; })) {
            if (h.count("l1_data_capacity_bytes_per_sm")) {
                require(!s.count("shared_carveout_bytes_per_sm"),
                        "dedicated L1 profile does not take carveout");
                l1_bytes = integer(h.at("l1_data_capacity_bytes_per_sm"));
            } else {
                require(h.count("unified_l1_shared_bytes_per_sm") &&
                            s.count("shared_carveout_bytes_per_sm"),
                        "L1 reads require effective capacity or a declared shared-memory carveout");
                const U pool = integer(h.at("unified_l1_shared_bytes_per_sm"));
                const U shared = integer(s.at("shared_carveout_bytes_per_sm"));
                const auto &allowed = h.at("shared_carveout_options_bytes").as_array();
                require(shared < pool && shared >= t.shared_bytes * plan.resident_blocks_per_unit &&
                            std::any_of(allowed.begin(), allowed.end(),
                                        [&](const JsonValue &v) { return integer(v) == shared; }),
                        "invalid shared-memory carveout for wave plan");
                l1_bytes = pool - shared;
            }
            require(l1_bytes >= sector && l1_bytes % sector == 0, "invalid L1 sector capacity");
        }
    }
    std::unordered_set<U> all, previous;
    // Save coalesced transactions once and replay them with the same cache across launches.
    std::vector<Transaction> stream;
    std::vector<size_t> wave_ends;
    std::ostringstream waves;
    U logical = 0;
    for (const auto &w : plan.waves) {
        std::unordered_set<U> current;
        for (U idx = w.first_block; idx < w.first_block + w.block_count; ++idx) {
            const auto b = kernel_block_region(d, idx);
            logical += (b.rows + b.columns) * d.k * elem;
            auto visit = [&](size_t id, U r, U c, U length, auto &&f) {
                const U begin = m[id].address(r, c, elem);
                const U end = begin + length * elem;
                for (U k = begin / sector; k <= (end - 1) / sector; ++k)
                    f(k);
            };
            for (U k = 0; k < d.k; k += t.tile_k) {
                const U depth = std::min(t.tile_k, d.k - k);
                for (U r = 0; r < b.rows; ++r)
                    visit(0, b.row + r, k, depth, [&](U x) { current.insert(x); });
                for (U r = 0; r < depth; ++r)
                    visit(1, k + r, b.column, b.columns, [&](U x) { current.insert(x); });
                for (const auto &op : inst) {
                    size_t id = op.matrix;
                    if (id == 2 && k + depth != d.k)
                        continue;
                    // Store operations are replayed after all inputs of the last K tile.
                    const U rows = id == 1 ? depth : b.rows, cols = id == 0 ? depth : b.columns;
                    const U row0 = id == 1 ? k : b.row, col0 = id == 0 ? k : b.column;
                    std::set<U> request;
                    for (const auto &l : op.lanes)
                        if (l.row < rows && l.col < cols)
                            visit(id, row0 + l.row, col0 + l.col,
                                  std::min(l.elements, cols - l.col),
                                  [&](U x) { request.insert(x); });
                    require(request.size() + stream.size() <= (1ULL << 24),
                            "sector replay exceeds enumerator budget");
                    for (U x : request)
                        stream.push_back({x, static_cast<uint32_t>(idx % hardware.compute_units),
                                          id == 2, x == *request.rbegin(), op.uses_l1});
                }
            }
        }
        U overlap = 0;
        for (U x : current) {
            overlap += previous.count(x);
            all.insert(x);
        }
        if (w.first_block)
            waves << ',';
        waves << "{\"first_cta\":" << w.first_block << ",\"ctas\":" << w.block_count
              << ",\"input_footprint_bytes\":" << current.size() * sector
              << ",\"previous_wave_overlap_bytes\":" << overlap * sector << "}";
        if (timed)
            wave_ends.push_back(stream.size());
        previous = std::move(current);
    }
    std::ostringstream out;
    out << "{\"status\":\"" << (detailed ? "conditional_sector_replay" : "footprint_only")
        << "\",\"hardware_id\":\"" << escape_json_string(hardware_id)
        << "\",\"sector_bytes\":" << sector << ",\"l2_capacity_bytes\":" << capacity
        << ",\"logical_input_bytes\":" << logical
        << ",\"unique_input_sector_bytes\":" << all.size() * sector << ",\"waves\":[" << waves.str()
        << "]";
    if (detailed) {
        Cache cache(capacity / sector);
        const U window = integer(s.at("read_issue_window_instructions"), 1024);
        require(window > 0, "read issue window must be positive");
        auto replay = [&](std::vector<Counts> *snapshots = nullptr) {
            return cache.replay(stream, window, hardware.compute_units, l1_bytes / sector,
                                wave_ends, snapshots);
        };
        std::vector<Counts> cold_waves, warm_waves;
        auto cold = replay(timed ? &cold_waves : nullptr);
        const U warmups = integer(s.at("warmup_launches"), 1024);
        require(warmups > 0, "warm scenario needs at least one launch");
        require(stream.size() * (warmups + 1) <= (1ULL << 29),
                "warm replay exceeds enumerator budget");
        for (U i = 1; i < warmups; ++i)
            replay();
        if (s.at("fill_c_before_target").as_bool()) {
            Counts ignored;
            for (U r = 0; r < d.m; ++r)
                for (U a = m[2].address(r, 0, elem) / sector;
                     a <= (m[2].address(r, d.n, elem) - 1) / sector; ++a)
                    cache.store(a, ignored);
        }
        auto warm = replay(timed ? &warm_waves : nullptr);
        out << ",\"l1_data_capacity_bytes_per_sm_used\":" << l1_bytes
            << ",\"l1_state\":\"cold_each_launch\",\"cta_to_sm\":\"round_robin_assumed\"";
        out << ",\"model\":\"fully_associative_sector_lru_writeback_serial_cta\",\"warmup_"
               "launches\":"
            << warmups << ",\"read_issue_window_instructions\":" << window
            << ",\"fill_c_before_target\":"
            << (s.at("fill_c_before_target").as_bool() ? "true" : "false")
            << ",\"cold\":" << counts(cold, sector) << ",\"warm\":" << counts(warm, sector);
        if (timed) {
            out << ",\"unified_duration_ps\":" << plan.duration_ps;
            auto emit = [&](const char *state, const std::vector<Counts> &snapshots) {
                auto timing = std::make_shared<LayeredMemoryTiming>();
                timing->hardware_id = hardware_id;
                timing->strategy_basis = kernel_strategy_identity(d.strategy);
                timing->cache_state = state;
                timing->m = d.m;
                timing->n = d.n;
                timing->k = d.k;
                timing->batch_count = d.batch_count;
                timing->l2_to_hbm_bandwidth = s.at("timing_l2_to_hbm_bandwidth").as_number();
                Counts before;
                for (size_t i = 0; i < plan.waves.size(); ++i) {
                    const auto &after = snapshots.at(i);
                    timing->waves.push_back({plan.waves[i].block_count,
                                             (after.reads - before.reads) * sector,
                                             (after.writes - before.writes) * sector,
                                             (after.fills - before.fills) * sector,
                                             (after.writebacks - before.writebacks) * sector});
                    before = after;
                }
                auto descriptor = d;
                descriptor.strategy.layered_memory = timing;
                auto result = model_kernel_launch(descriptor, hardware, *rates);
                out << ",\"" << state << "_timing\":{\"duration_ps\":" << result.duration_ps
                    << ",\"layered_memory\":" << layered_memory_json(*timing) << "}";
            };
            emit("cold", cold_waves);
            emit("warm", warm_waves);
        }
    }
    return out.str() + "}";
}
} // namespace TileSim::Core
