#include "Core/TileLangKernelProgram.h"
#include "Core/DeterministicDesKernel.h"
#include "Core/JsonValue.h"
#include "Core/DenseStateArchive.h"
#include "DenseArchiveBuildVersion.h"
#include "Core/Sha256.h"
#include "Core/TextSupport.h"
#include <algorithm>
#include <charconv>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <vector>

namespace TileSim::Core {
namespace {
void need(bool ok, const std::string& code) { if (!ok) throw std::runtime_error(code); }
uint64_t number(const JsonObject& o, const std::string& key, uint64_t limit=4096) {
    const auto& v=o.at(key); need(v.is_number(),"KERNEL_INTEGER_REQUIRED:"+key);
    const auto& s=v.as_number_token(); uint64_t n=0;
    const auto p=std::from_chars(s.data(),s.data()+s.size(),n);
    need(p.ec==std::errc{} && p.ptr==s.data()+s.size() && n<=limit,"KERNEL_INTEGER_RANGE:"+key); return n;
}
std::string quote(const std::string& s) { return "\""+escape_json_string(s)+"\""; }
using Task=TileLangTask;
using Op=TileLangOp;
struct Buffer {
    std::string state="free"; int64_t task=-1,k=-1; uint64_t version=0,issued=0,done=0;
    std::vector<int64_t> a,b;
};
struct Worker {
    int64_t task=-1; uint64_t computed=0; bool c_busy=false,c_ready=false;
    std::vector<int64_t> acc,shared; std::vector<Buffer> buffers;
};
// All mutable callback-owned state travels with the shared DES checkpoint.
struct KernelState {
    std::vector<Worker> workers;
    std::vector<int64_t> output;
    std::set<uint64_t> stored, finished;
    std::map<std::string, uint64_t> remaining, available, waits;
    std::map<std::string, std::string> resources;
    uint64_t transferred = 0, flops = 0, completed_ops = 0, acquisitions = 0, releases = 0;
    std::vector<std::string> timeline;
};
struct KernelSnapshot {
    std::string program_sha;
    KernelState state;
    DesCheckpoint des;
};
std::string hex_bytes(const std::string &bytes) {
    std::string out;
    for (unsigned char c : bytes) {
        out += "0123456789abcdef"[c >> 4];
        out += "0123456789abcdef"[c & 15];
    }
    return out;
}
std::string checkpoint_encode(KernelSnapshot copy) {
    DenseArchive::Archive a;
    a(copy);
    need(a.bytes.size() <= 8ULL * 1024 * 1024, "KERNEL_CHECKPOINT_SIZE");
    return "{\"schema_version\":\"tilesim.tilelang_checkpoint.v1\",\"build_fingerprint\":" +
           quote(TILESIM_DENSE_ARCHIVE_LAYOUT) +
           ",\"payload_sha256\":" + quote(Core::sha256_content(a.bytes)) +
           ",\"payload_hex\":" + quote(hex_bytes(a.bytes)) + "}";
}
KernelSnapshot checkpoint_decode(const std::string &text) {
    need(text.size() <= 17ULL * 1024 * 1024, "KERNEL_CHECKPOINT_SIZE");
    const auto v = JsonParser(text).parse();
    const auto &o = v.as_object();
    need(o.size() == 4 && get_string(o, "schema_version") == "tilesim.tilelang_checkpoint.v1" &&
             get_string(o, "build_fingerprint") == TILESIM_DENSE_ARCHIVE_LAYOUT,
         "KERNEL_CHECKPOINT_VERSION");
    const auto h = get_string(o, "payload_hex");
    need(h.size() % 2 == 0 && h.size() <= 16ULL * 1024 * 1024, "KERNEL_CHECKPOINT_SIZE");
    std::string bytes;
    bytes.reserve(h.size() / 2);
    for (size_t i = 0; i < h.size(); i += 2) {
        auto a = std::string("0123456789abcdef").find(h[i]);
        auto b = std::string("0123456789abcdef").find(h[i + 1]);
        need(a < 16 && b < 16, "KERNEL_CHECKPOINT_HEX");
        bytes += static_cast<char>((a << 4) | b);
    }
    need(Core::sha256_content(bytes) == get_string(o, "payload_sha256"),
         "KERNEL_CHECKPOINT_CHECKSUM");
    KernelSnapshot snap;
    DenseArchive::Archive a(bytes);
    a(snap);
    a.finish();
    return snap;
}
SimulationEventIngressRecord event(const std::string& id,const std::string& kind,uint64_t time,
                                  const Op& op,const Task& task,std::vector<std::string> deps) {
    SimulationEventIngressRecord r; r.boundary=StableSimulationBoundary::ExecutionFragment;
    r.origin=SimulationEventOrigin::DevicePerformanceModel;
    r.event.header.contract_kind="simulation_event";r.event.header.object_id=id;
    r.event.event_id=id;r.event.subject_id="cta:"+std::to_string(task.worker);
    r.event.event_kind=kind+":"+op.kind;r.event.event_time_ps=time;r.event.dependency_event_ids=std::move(deps);return r;
}
int64_t input_a(uint64_t i,uint64_t k) { return static_cast<int64_t>((i*3+k*5)%7)-3; }
int64_t input_b(uint64_t k,uint64_t j) { return static_cast<int64_t>((k*2+j*3)%5)-2; }
}
TileLangProgram parse_tilelang_kernel_program(const std::string& text) {
    need(text.size()<=8ULL*1024*1024,"KERNEL_PROGRAM_SIZE");
    const auto value=JsonParser(text).parse();const auto& root=value.as_object();
    need(get_string(root,"schema_version")=="tilesim.tilelang_kernel_program.v1" &&
         get_string(root,"lowering")=="declared_async_ring_v1" &&
         (get_string(root,"input_values")=="bounded_integer_A3K5mod7_B2N3mod5_v1" ||
          get_string(root,"input_values")=="not_materialized_execution_structure_v1") &&
         get_string(root,"cost_scope")=="declared_uncalibrated_not_compiled_gpu_timing" &&
         get_string(root,"claim_scope")=="cpu_source_semantics_and_synthetic_consistency","KERNEL_SCHEMA_OR_SCOPE");
    const auto& source=root.at("source").as_object();const auto source_sha=get_string(source,"sha256");
    need(source_sha.size()==64 && source_sha.find_first_not_of("0123456789abcdef")==std::string::npos &&
         (get_string(source,"selected")=="main" || get_string(source,"selected")=="main_persistent_primitive"),"KERNEL_SOURCE_IDENTITY_REQUIRED");
    const auto& p=root.at("parameters").as_object();
    need(root.size()==9,"KERNEL_ROOT_FIELDS_UNSUPPORTED");
    const std::set<std::string> parameter_fields={"M","N","K","block_M","block_N","block_K","num_stages","sm_num","threads","dtype","accum_dtype","use_persistent_primitive","costs"};
    for(const auto& [key,value]:p){(void)value;need(parameter_fields.count(key),"KERNEL_PARAMETER_UNSUPPORTED:"+key);}

    const bool materialize = get_string(root,"input_values")=="bounded_integer_A3K5mod7_B2N3mod5_v1";
    const auto M=number(p,"M",65536),N=number(p,"N",65536),K=number(p,"K",65536),BM=number(p,"block_M"),BN=number(p,"block_N"),BK=number(p,"block_K");
    const auto stages=number(p,"num_stages"),workers=number(p,"sm_num"),threads=number(p,"threads");
    need(p.at("use_persistent_primitive").is_bool(),"KERNEL_BRANCH_BOOLEAN_REQUIRED");
    const bool primitive=p.at("use_persistent_primitive").as_bool();
    const uint64_t group=primitive && BN?std::min<uint64_t>(8,N/BN):8;
    need(M && N && K && BM && BN && BK && workers && stages>=2 && stages<=4 &&
         M%BM==0 && N%BN==0 && K%BK==0 && group && (N/BN)%group==0 && (!materialize || (K<=128 && M*N*K<=1048576 && M*N<=4096)) &&
         (threads==128 || threads==256) && (get_string(p,"dtype")=="float16" || get_string(p,"dtype")=="bfloat16") && get_string(p,"accum_dtype")=="float" &&
         (primitive?workers<=(M/BM)*(N/BN):true) &&
         get_string(source,"selected")== (primitive?"main_persistent_primitive":"main"),"KERNEL_SHAPE_OR_VARIANT_UNSUPPORTED");
    const uint64_t kc=K/BK,tiles=(M/BM)*(N/BN);
    need(tiles*(4+6*kc)<=10000,"KERNEL_OPERATION_BUDGET");
    const auto& costs=p.at("costs").as_object();
    const auto copy_rate=number(costs,"copy_bytes_per_ps",1000000),compute_rate=number(costs,"compute_flops_per_ps",1000000),control=number(costs,"control_ps",1000000),epilogue=number(costs,"epilogue_ps",1000000);
    need(copy_rate && compute_rate && control && epilogue,"KERNEL_DECLARED_COST_REQUIRED");
    std::vector<Task> tasks;std::set<std::pair<uint64_t,uint64_t>> regions;std::set<uint64_t> tile_ids;
    for(const auto& item:root.at("tasks").as_array()) {
        const auto& x=item.as_object();Task t{number(x,"id",10000),number(x,"worker"),number(x,"iteration"),number(x,"tile_id",100000),number(x,"row"),number(x,"column")};
        need(t.id==tasks.size() && t.worker<workers && t.tile==workers*t.iteration+t.worker && t.tile<tiles &&
             t.row==(t.tile/group)%(M/BM) && t.column==t.tile%group+(t.tile/group)/(M/BM)*group && t.row<M/BM && t.column<N/BN &&
             regions.emplace(t.row,t.column).second && tile_ids.insert(t.tile).second,"KERNEL_TASK_MAPPING_INVALID");
        tasks.push_back(t);
    }
    need(tasks.size()==tiles,"KERNEL_TASK_COVERAGE");
    const std::set<std::string> kinds={"clear","acquire","copy_a","copy_b","ready","gemm","release","epilogue","store","task_done"};
    const std::set<std::string> per_k={"acquire","copy_a","copy_b","ready","gemm","release"};
    std::map<std::string,Op> ops;std::set<std::string> semantic;
    for(const auto& item:root.at("operations").as_array()) {
        const auto& x=item.as_object();Op o{get_string(x,"id"),get_string(x,"kind"),number(x,"task",10000),number(x,"k"),number(x,"slot"),get_string_array(x,"dependencies")};
        need(!o.id.empty() && kinds.count(o.kind) && o.task<tasks.size() && o.k<kc && o.slot==o.k%stages &&
             (per_k.count(o.kind) || o.k==0) &&
             semantic.insert(std::to_string(o.task)+":"+o.kind+":"+std::to_string(o.k)).second && ops.emplace(o.id,o).second,"KERNEL_OPERATION_ID_OR_RANGE");
    }
    need(ops.size()==tasks.size()*(4+6*kc) && ops.size()<=10000,"KERNEL_OPERATION_COVERAGE");
    std::map<std::string,uint64_t> remaining;std::map<std::string,std::vector<std::string>> followers;
    for(const auto& [id,o]:ops) {
        std::set<std::string> unique;
        for(const auto& dep:o.deps) {need(dep!=id && ops.count(dep) && unique.insert(dep).second,"KERNEL_DEPENDENCY_INVALID");followers[dep].push_back(id);}
        remaining[id]=o.deps.size();
    }
    TileLangProgram parsed;
    parsed.materialize_payload=materialize;
    parsed.dtype=get_string(p,"dtype");
    parsed.M=M;
    parsed.N=N;
    parsed.K=K;
    parsed.BM=BM;
    parsed.BN=BN;
    parsed.BK=BK;
    parsed.stages=stages;
    parsed.workers=workers;
    parsed.threads=threads;
    parsed.group=group;
    parsed.kc=kc;
    parsed.tiles=tiles;
    parsed.copy_rate=copy_rate;
    parsed.compute_rate=compute_rate;
    parsed.control=control;
    parsed.epilogue=epilogue;
    parsed.primitive=primitive;
    parsed.source_sha=source_sha;
    parsed.tasks=tasks;
    parsed.ops=ops;
    parsed.remaining=remaining;
    parsed.followers=followers;
    parsed.selected=get_string(source,"selected");return parsed;
}
TileLangKernelRunResult run_tilelang_kernel_program(const std::string& text, const TileLangKernelRunOptions& options) {
    need(options.max_events>0 && options.max_events<=40000,"KERNEL_RUN_LIMIT");
    auto parsed=parse_tilelang_kernel_program(text);
    const auto M=parsed.M;
    const auto N=parsed.N;
    const auto K=parsed.K;
    const auto BM=parsed.BM;
    const auto BN=parsed.BN;
    const auto BK=parsed.BK;
    const auto stages=parsed.stages;
    const auto workers=parsed.workers;
    const auto group=parsed.group;
    const auto kc=parsed.kc;
    const auto copy_rate=parsed.copy_rate;
    const auto compute_rate=parsed.compute_rate;
    const auto control=parsed.control;
    const auto epilogue=parsed.epilogue;
    const auto round_output=[precision=parsed.dtype=="bfloat16"?8U:11U](int64_t value) {
        const bool negative=value<0;
        uint64_t x=static_cast<uint64_t>(negative?-value:value), magnitude=x;
        unsigned bits=0; while(magnitude){++bits;magnitude>>=1;}
        if(bits<=precision)return value;
        const unsigned shift=bits-precision;
        const uint64_t mask=(uint64_t{1}<<shift)-1, halfway=uint64_t{1}<<(shift-1);
        uint64_t upper=x>>shift;
        if((x&mask)>halfway || ((x&mask)==halfway && (upper&1)))++upper;
        return negative?-static_cast<int64_t>(upper<<shift):static_cast<int64_t>(upper<<shift);
    };
    const auto source_sha=parsed.source_sha;
    const auto& tasks=parsed.tasks;const auto& ops=parsed.ops;
    auto remaining=parsed.remaining;auto& followers=parsed.followers;
    const auto ceildiv=[](uint64_t a,uint64_t b){return a/b+static_cast<uint64_t>(a%b!=0);};
    need(parsed.materialize_payload,"KERNEL_NUMERICAL_PAYLOAD_NOT_DECLARED");
    KernelSnapshot snapshot; snapshot.program_sha=Core::sha256_content(text);
    snapshot.state.workers.resize(workers);for(auto& w:snapshot.state.workers)w.buffers.resize(stages);
    snapshot.state.output.resize(M*N);snapshot.state.remaining=remaining;
    if (!options.checkpoint.empty()) {
        auto imported = checkpoint_decode(options.checkpoint);
        need(imported.program_sha == snapshot.program_sha, "KERNEL_CHECKPOINT_PROGRAM_MISMATCH");
        snapshot = std::move(imported);
    }
    auto &state = snapshot.state.workers;
    auto &output = snapshot.state.output;
    auto &stored = snapshot.state.stored;
    auto &finished = snapshot.state.finished;
    remaining = snapshot.state.remaining;
    auto &available = snapshot.state.available;
    auto &waits = snapshot.state.waits;
    auto &resources = snapshot.state.resources;
    auto &transferred = snapshot.state.transferred;
    auto &flops = snapshot.state.flops;
    auto &completed_ops = snapshot.state.completed_ops;
    auto &acquisitions = snapshot.state.acquisitions;
    auto &releases = snapshot.state.releases;
    auto &timeline = snapshot.state.timeline;
    std::string failure_detail, failure_event;
    auto start = [&](const Op &o, uint64_t time) {
        std::vector<std::string> deps;
        for (const auto &d : o.deps)
            deps.push_back("done:" + d);
        return event("start:" + o.id, "start", time, o, tasks.at(o.task), std::move(deps));
    };
    SimulationEventIngressBatch initial;
    for (const auto &[id, o] : ops)
        if (!remaining[id])
            initial.records.push_back(start(o, 0));
    need(!initial.records.empty(), "KERNEL_DEPENDENCY_CYCLE");
    DesRunConfiguration config;
    config.run_id = "tilelang-persistent-gemm";
    config.configuration_digest = snapshot.program_sha;
    config.max_committed_events = options.max_events;
    config.max_same_time_commits = 20000;
    config.stop_time_ps = options.stop_time_ps;
    if (!options.checkpoint.empty()) {
        const auto &cp = snapshot.des;
        need(cp.run_id == config.run_id && cp.attempt_id == config.attempt_id &&
                 cp.configuration_digest == snapshot.program_sha &&
                 cp.logical_time_ps <= options.stop_time_ps,
             "KERNEL_CHECKPOINT_IDENTITY_OR_TIME");
        need(state.size() == workers && output.size() == M * N && remaining.size() == ops.size() &&
                 timeline.size() == cp.committed_events.size(),
             "KERNEL_CHECKPOINT_STATE_SHAPE");
        std::map<std::string, const SimulationEventIngressRecord *> committed, pending;
        std::map<std::string, uint64_t> expected_available, expected_waits, versions;
        std::map<std::string, std::string> expected_resources;
        uint64_t expected_bytes = 0, expected_flops = 0, expected_done = 0, expected_acquire = 0,
                 expected_release = 0;
        std::set<uint64_t> expected_stored, expected_finished;
        std::map<std::pair<uint64_t, uint64_t>, Buffer> trace_buffers;
        const auto duration = [&](const Op &o) {
            if (o.kind == "copy_a")
                return ceildiv(BM * BK * 2, copy_rate);
            if (o.kind == "copy_b")
                return ceildiv(BK * BN * 2, copy_rate);
            if (o.kind == "store")
                return ceildiv(BM * BN * 2, copy_rate);
            if (o.kind == "gemm")
                return ceildiv(2 * BM * BN * BK, compute_rate);
            return o.kind == "epilogue" ? epilogue : control;
        };
        const auto resource = [&](const Op &o) {
            return o.kind == "copy_a" || o.kind == "copy_b" || o.kind == "store"
                       ? std::string("memory_port")
                   : o.kind == "gemm" || o.kind == "epilogue"
                       ? "compute:" + std::to_string(tasks[o.task].worker)
                       : std::string();
        };
        auto encoded = [](auto v) {
            DenseArchive::Archive a;
            a(v);
            return a.bytes;
        };
        for (size_t i = 0; i < cp.committed_events.size(); ++i) {
            const auto &e = cp.committed_events[i];
            const auto &ev = e.event;
            const auto split = ev.event_id.find(':');
            need(split != std::string::npos && ops.count(ev.event_id.substr(split + 1)),
                 "KERNEL_CHECKPOINT_EVENT");
            const auto phase = ev.event_id.substr(0, split);
            const auto &o = ops.at(ev.event_id.substr(split + 1));
            const auto &task = tasks[o.task];
            uint64_t expected_time = 0;
            SimulationEventIngressRecord expected;
            if (phase == "start") {
                for (const auto &dep : o.deps) {
                    need(committed.count("done:" + dep), "KERNEL_CHECKPOINT_CAUSALITY");
                    expected_time =
                        std::max(expected_time, committed.at("done:" + dep)->event.event_time_ps);
                }
                expected = start(o, expected_time);
                const auto res = resource(o);
                const auto begin =
                    res.empty() ? expected_time : std::max(expected_time, expected_available[res]);
                need(begin <= UINT64_MAX - duration(o), "KERNEL_CHECKPOINT_TIME");
                if (!res.empty())
                    expected_available[res] = begin + duration(o);
                expected_waits[o.id] = begin - expected_time;
                expected_resources[o.id] = res;
            } else if (phase == "begin") {
                need(committed.count("start:" + o.id), "KERNEL_CHECKPOINT_CAUSALITY");
                expected_time =
                    committed.at("start:" + o.id)->event.event_time_ps + expected_waits.at(o.id);
                expected = event(ev.event_id, phase, expected_time, o, task, {"start:" + o.id});
                expected_acquire += o.kind == "acquire";
            } else {
                need(phase == "done" && committed.count("begin:" + o.id),
                     "KERNEL_CHECKPOINT_CAUSALITY");
                expected_time = committed.at("begin:" + o.id)->event.event_time_ps + duration(o);
                expected = event(ev.event_id, phase, expected_time, o, task, {"begin:" + o.id});
                ++expected_done;
                if (o.kind == "copy_a")
                    expected_bytes += BM * BK * 2;
                if (o.kind == "copy_b")
                    expected_bytes += BK * BN * 2;
                if (o.kind == "store") {
                    expected_bytes += BM * BN * 2;
                    expected_stored.insert(o.task);
                }
                if (o.kind == "task_done")
                    expected_finished.insert(o.task);
                if (o.kind == "gemm")
                    expected_flops += 2 * BM * BN * BK;
                expected_release += o.kind == "release";
            }
            need(encoded(e) == encoded(expected) && expected_time <= cp.logical_time_ps &&
                     (i == 0 ||
                      e.event.event_time_ps >= cp.committed_events[i - 1].event.event_time_ps) &&
                     committed.emplace(ev.event_id, &e).second,
                 "KERNEL_CHECKPOINT_EVENT_OR_ORDER");
            ++versions[ev.subject_id];
            auto &trace_buffer = trace_buffers[{task.worker, o.slot}];
            if (phase == "begin" && o.kind == "acquire") {
                trace_buffer.state = "loading";
                trace_buffer.task = static_cast<int64_t>(o.task);
                trace_buffer.k = static_cast<int64_t>(o.k);
                trace_buffer.done = 0;
                ++trace_buffer.version;
            }
            if (phase == "done" && o.kind == "copy_a")
                trace_buffer.done |= 1;
            if (phase == "done" && o.kind == "copy_b")
                trace_buffer.done |= 2;
            if (phase == "done" && o.kind == "ready")
                trace_buffer.state = "ready";
            if (phase == "begin" && o.kind == "gemm")
                trace_buffer.state = "reading";
            if (phase == "done" && o.kind == "gemm")
                trace_buffer.state = "consumed";
            if (phase == "done" && o.kind == "release") {
                trace_buffer.state = "free";
                trace_buffer.task = trace_buffer.k = -1;
            }
            const auto row_value = JsonParser(timeline[i]).parse();
            const auto &row = row_value.as_object();
            const auto signed_number = [&](const std::string &key) {
                const auto &token = row.at(key).as_number_token();
                int64_t n = 0;
                const auto parsed = std::from_chars(token.data(), token.data() + token.size(), n);
                need(parsed.ec == std::errc{} && parsed.ptr == token.data() + token.size(),
                     "KERNEL_CHECKPOINT_TIMELINE");
                return n;
            };
            need(get_string(row, "id") == ev.event_id && get_string(row, "phase") == phase &&
                     get_string(row, "kind") == o.kind &&
                     number(row, "time_ps", UINT64_MAX) == expected_time &&
                     number(row, "task") == o.task && number(row, "worker") == task.worker &&
                     number(row, "k") == o.k && number(row, "slot") == o.slot &&
                     get_string(row, "slot_state") == trace_buffer.state &&
                     signed_number("owner_task") == trace_buffer.task &&
                     signed_number("owner_k") == trace_buffer.k &&
                     number(row, "version", UINT64_MAX) == trace_buffer.version &&
                     number(row, "copy_done_mask") == trace_buffer.done &&
                     number(row, "queue_wait_ps", UINT64_MAX) == expected_waits.at(o.id) &&
                     get_string(row, "resource") == expected_resources.at(o.id) &&
                     get_string_array(row, "dependencies") == ev.dependency_event_ids,
                 "KERNEL_CHECKPOINT_TIMELINE");
        }
        need(cp.logical_time_ps == (cp.committed_events.empty()
                                        ? 0
                                        : cp.committed_events.back().event.event_time_ps) &&
                 cp.subject_versions == versions &&
                 cp.completed_event_ids.size() == committed.size(),
             "KERNEL_CHECKPOINT_LEDGER");
        std::set<std::string> completed_ids(cp.completed_event_ids.begin(),
                                            cp.completed_event_ids.end());
        need(completed_ids.size() == committed.size(), "KERNEL_CHECKPOINT_LEDGER");
        for (const auto &[id, e] : committed) {
            (void)e;
            need(completed_ids.count(id), "KERNEL_CHECKPOINT_LEDGER");
        }
        for (const auto &e : cp.pending_events)
            need(pending.emplace(e.event.event_id, &e).second && !committed.count(e.event.event_id),
                 "KERNEL_CHECKPOINT_PENDING");
        size_t frontier = 0;
        for (const auto &[id, o] : ops) {
            uint64_t unresolved = 0;
            for (const auto &dep : o.deps)
                unresolved += !committed.count("done:" + dep);
            need(remaining.at(id) == unresolved, "KERNEL_CHECKPOINT_DEPENDENCIES");
            if (committed.count("done:" + id))
                continue;
            SimulationEventIngressRecord expected;
            bool required = true;
            if (committed.count("begin:" + id))
                expected = event("done:" + id, "done",
                                 committed.at("begin:" + id)->event.event_time_ps + duration(o), o,
                                 tasks[o.task], {"begin:" + id});
            else if (committed.count("start:" + id))
                expected =
                    event("begin:" + id, "begin",
                          committed.at("start:" + id)->event.event_time_ps + expected_waits.at(id),
                          o, tasks[o.task], {"start:" + id});
            else if (!unresolved) {
                uint64_t t = 0;
                for (const auto &dep : o.deps)
                    t = std::max(t, committed.at("done:" + dep)->event.event_time_ps);
                expected = start(o, t);
            } else
                required = false;
            if (required) {
                ++frontier;
                need(pending.count(expected.event.event_id) &&
                         encoded(*pending.at(expected.event.event_id)) == encoded(expected),
                     "KERNEL_CHECKPOINT_PENDING");
            }
        }
        need(frontier == pending.size() && available == expected_available &&
                 resources == expected_resources && waits == expected_waits,
             "KERNEL_CHECKPOINT_RESOURCE_OR_FRONTIER");
        need(transferred == expected_bytes && flops == expected_flops &&
                 completed_ops == expected_done && acquisitions == expected_acquire &&
                 releases == expected_release && stored == expected_stored &&
                 finished == expected_finished,
             "KERNEL_CHECKPOINT_COUNTERS");
        // Validate owner metadata from committed facts. No historical transition handler is
        // executed.
        std::map<std::tuple<std::string, uint64_t, uint64_t>, std::string> semantic_ids;
        std::map<uint64_t, const Task *> last_tasks;
        std::map<std::pair<uint64_t, uint64_t>, const Op *> last_acquires;
        for (const auto &[id, o] : ops)
            semantic_ids[{o.kind, o.task, o.k}] = id;
        for (const auto &e : cp.committed_events)
            if (e.event.event_id.rfind("begin:", 0) == 0) {
                const auto &o = ops.at(e.event.event_id.substr(6));
                if (o.kind == "clear")
                    last_tasks[tasks[o.task].worker] = &tasks[o.task];
                if (o.kind == "acquire")
                    last_acquires[{tasks[o.task].worker, o.slot}] = &o;
            }
        const auto happened = [&](const std::string &kind, uint64_t task, uint64_t k,
                                  const std::string &phase) {
            const auto it = semantic_ids.find({kind, task, k});
            return it != semantic_ids.end() && committed.count(phase + ":" + it->second) != 0;
        };
        for (uint64_t wi = 0; wi < workers; ++wi) {
            const auto &w = state[wi];
            need(w.buffers.size() == stages, "KERNEL_CHECKPOINT_BUFFER_SHAPE");
            const Task *last = last_tasks.count(wi) ? last_tasks.at(wi) : nullptr;
            const int64_t owner =
                last && !finished.count(last->id) ? static_cast<int64_t>(last->id) : -1;
            uint64_t computed = 0;
            if (last)
                for (uint64_t k = 0; k < kc; ++k)
                    computed += happened("gemm", last->id, k, "done");
            const bool busy =
                last && happened("epilogue", last->id, 0, "begin") && !stored.count(last->id);
            const bool ready =
                last && happened("epilogue", last->id, 0, "done") && !stored.count(last->id);
            need(w.task == owner && w.computed == computed && w.c_busy == busy &&
                     w.c_ready == ready,
                 "KERNEL_CHECKPOINT_WORKER_OWNER");
            std::vector<int64_t> expected_acc;
            if (last && !finished.count(last->id) && happened("clear", last->id, 0, "done")) {
                expected_acc.assign(BM * BN, 0);
                for (uint64_t i = 0; i < BM; ++i)
                    for (uint64_t j = 0; j < BN; ++j)
                        for (uint64_t k = 0; k < computed * BK; ++k)
                            expected_acc[i * BN + j] +=
                                input_a(last->row * BM + i, k) * input_b(k, last->column * BN + j);
            }
            auto expected_shared=expected_acc;
            for(auto &value:expected_shared)value=round_output(value);
            need(w.acc == expected_acc &&
                     w.shared == (ready ? expected_shared : std::vector<int64_t>{}),
                 "KERNEL_CHECKPOINT_ACCUMULATOR");
            for (uint64_t slot = 0; slot < stages; ++slot) {
                const auto it = last_acquires.find({wi, slot});
                const Op *acquire = it == last_acquires.end() ? nullptr : it->second;
                const Task *active = acquire ? &tasks[acquire->task] : nullptr;
                const uint64_t last_k = acquire ? acquire->k : 0;
                uint64_t version = 0;
                for (const auto &t : tasks)
                    if (t.worker == wi)
                        for (uint64_t k = slot; k < kc; k += stages)
                            version += happened("acquire", t.id, k, "begin");
                Buffer expected;
                expected.version = version;
                if (active) {
                    const auto id = active->id;
                    const auto k = last_k;
                    expected.issued = (happened("copy_a", id, k, "begin") ? 1 : 0) |
                                      (happened("copy_b", id, k, "begin") ? 2 : 0);
                    expected.done = (happened("copy_a", id, k, "done") ? 1 : 0) |
                                    (happened("copy_b", id, k, "done") ? 2 : 0);
                    if (!happened("release", id, k, "done")) {
                        expected.task = static_cast<int64_t>(id);
                        expected.k = static_cast<int64_t>(k);
                        expected.state = "loading";
                        if (happened("ready", id, k, "done"))
                            expected.state = "ready";
                        if (happened("gemm", id, k, "begin"))
                            expected.state = "reading";
                        if (happened("gemm", id, k, "done"))
                            expected.state = "consumed";
                        if (expected.done & 1) {
                            expected.a.resize(BM * BK);
                            for (uint64_t i = 0; i < BM; ++i)
                                for (uint64_t x = 0; x < BK; ++x)
                                    expected.a[i * BK + x] =
                                        input_a(active->row * BM + i, k * BK + x);
                        }
                        if (expected.done & 2) {
                            expected.b.resize(BK * BN);
                            for (uint64_t x = 0; x < BK; ++x)
                                for (uint64_t j = 0; j < BN; ++j)
                                    expected.b[x * BN + j] =
                                        input_b(k * BK + x, active->column * BN + j);
                        }
                    }
                }
                need(encoded(w.buffers[slot]) == encoded(expected),
                     "KERNEL_CHECKPOINT_BUFFER_STATE");
            }
        }
        // Numeric consistency is a bounded oracle comparison, never a substitute for restored
        // payloads.
        std::vector<int64_t> expected_output(M * N, 0);
        for (const auto id : stored) {
            const auto &t = tasks.at(id);
            for (uint64_t i = 0; i < BM; ++i)
                for (uint64_t j = 0; j < BN; ++j)
                    for (uint64_t k = 0; k < K; ++k)
                        expected_output[(t.row * BM + i) * N + t.column * BN + j] +=
                            input_a(t.row * BM + i, k) * input_b(k, t.column * BN + j);
        }
        for(auto &value:expected_output)value=round_output(value);
        need(output == expected_output, "KERNEL_CHECKPOINT_OUTPUT");
    }
    const auto restored_events = snapshot.des.committed_events.size();
    uint64_t executed_events=0;
    const auto handler=[&](const auto& e,uint64_t) {
      try {
        ++executed_events;
        DesTransition transition;const auto& ev=e.event;const auto split=ev.event_id.find(':');const auto phase=ev.event_id.substr(0,split);const auto& o=ops.at(ev.event_id.substr(split+1));
        const auto& t=tasks.at(o.task);auto& w=state.at(t.worker);auto& b=w.buffers.at(o.slot);const auto now=ev.event_time_ps;
        const auto owned=[&] {need(w.task==static_cast<int64_t>(o.task) && b.task==static_cast<int64_t>(o.task) && b.k==static_cast<int64_t>(o.k),"KERNEL_BUFFER_OWNER_MISMATCH:"+o.id);};
        uint64_t bytes=0,duration=control;
        if(o.kind=="copy_a")bytes=BM*BK*2;
        if(o.kind=="copy_b")bytes=BK*BN*2;
        if(o.kind=="store")bytes=BM*BN*2;
        if(bytes)duration=ceildiv(bytes,copy_rate);
        if(o.kind=="gemm")duration=ceildiv(2*BM*BN*BK,compute_rate);
        if(o.kind=="epilogue")duration=epilogue;
        if(phase=="start") {
            const std::string resource=bytes?"memory_port":(o.kind=="gemm" || o.kind=="epilogue"?"compute:"+std::to_string(t.worker):"");
            const auto begin=resource.empty()?now:std::max(now,available[resource]);
            need(begin<=UINT64_MAX-duration,"KERNEL_TIME_OVERFLOW");if(!resource.empty())available[resource]=begin+duration;
            waits[o.id]=begin-now;resources[o.id]=resource;
            transition.emitted_events.push_back(event("begin:"+o.id,"begin",begin,o,t,{ev.event_id}));
        } else if(phase=="begin") {
            if(o.kind=="clear") {
                need(w.task==-1 && !w.c_busy,"KERNEL_PERSISTENT_TASK_OVERLAP");
                for(const auto& slot:w.buffers)need(slot.state=="free","KERNEL_TASK_BUFFER_LEAK");
                w.task=static_cast<int64_t>(o.task);w.computed=0;
            } else {
                need(w.task==static_cast<int64_t>(o.task),"KERNEL_TASK_NOT_ACTIVE:"+o.id);
                if(o.kind=="acquire") {
                    need(b.state=="free","KERNEL_BUFFER_REUSE_BEFORE_RELEASE:"+o.id);
                    b.state="loading";b.task=static_cast<int64_t>(o.task);b.k=static_cast<int64_t>(o.k);b.issued=b.done=0;++b.version;++acquisitions;
                } else if(o.kind=="copy_a" || o.kind=="copy_b") {
                    owned();const uint64_t bit=o.kind=="copy_a"?1:2;need(b.state=="loading" && !(b.issued&bit),"KERNEL_COPY_LIFECYCLE");b.issued|=bit;
                } else if(o.kind=="ready") {owned();need(b.state=="loading" && b.done==3,"KERNEL_READY_BEFORE_COPY_COMPLETION");}
                else if(o.kind=="gemm") {owned();need(b.state=="ready" && w.computed==o.k,"KERNEL_CONSUME_BEFORE_READY_OR_K_ORDER:"+o.id);b.state="reading";}
                else if(o.kind=="release") {owned();need(b.state=="consumed","KERNEL_RELEASE_BEFORE_CONSUMPTION");}
                else if(o.kind=="epilogue") {
                    need(w.computed==kc && !w.c_busy,"KERNEL_EPILOGUE_BEFORE_COMPUTE");
                    for(const auto& slot:w.buffers) { need(slot.state=="free","KERNEL_EPILOGUE_BUFFER_LEAK"); }
                    w.c_busy=true;
                } else if(o.kind=="store") need(w.c_ready && w.c_busy && !stored.count(o.task),"KERNEL_STORE_BEFORE_READY_OR_DUPLICATE");
                else if(o.kind=="task_done") need(stored.count(o.task) && !w.c_busy && !finished.count(o.task),"KERNEL_COMPLETION_BEFORE_STORE_OR_DUPLICATE");
            }
            need(now<=UINT64_MAX-duration,"KERNEL_TIME_OVERFLOW");transition.emitted_events.push_back(event("done:"+o.id,"done",now+duration,o,t,{ev.event_id}));
        } else {
            need(phase=="done","KERNEL_EVENT_PHASE");++completed_ops;
            if(o.kind=="clear")w.acc.assign(BM*BN,0);
            else if(o.kind=="copy_a") {
                owned();b.a.resize(BM*BK);for(uint64_t i=0;i<BM;++i)for(uint64_t k=0;k<BK;++k)b.a[i*BK+k]=input_a(t.row*BM+i,o.k*BK+k);b.done|=1;transferred+=bytes;
            } else if(o.kind=="copy_b") {
                owned();b.b.resize(BK*BN);for(uint64_t k=0;k<BK;++k)for(uint64_t j=0;j<BN;++j)b.b[k*BN+j]=input_b(o.k*BK+k,t.column*BN+j);b.done|=2;transferred+=bytes;
            } else if(o.kind=="ready") {owned();need(b.done==3,"KERNEL_READY_MASK");b.state="ready";}
            else if(o.kind=="gemm") {
                owned();need(b.state=="reading" && b.a.size()==BM*BK && b.b.size()==BK*BN && w.acc.size()==BM*BN,"KERNEL_PAYLOAD_NOT_READY");
                for(uint64_t i=0;i<BM;++i)for(uint64_t j=0;j<BN;++j)for(uint64_t k=0;k<BK;++k)w.acc[i*BN+j]+=b.a[i*BK+k]*b.b[k*BN+j];
                ++w.computed;b.state="consumed";flops+=2*BM*BN*BK;
            } else if(o.kind=="release") {owned();b.state="free";b.task=b.k=-1;b.a.clear();b.b.clear();++releases;}
            else if(o.kind=="epilogue") {w.shared=w.acc;for(auto &value:w.shared)value=round_output(value);w.c_ready=true;}
            else if(o.kind=="store") {
                need(w.c_ready && w.shared.size()==BM*BN,"KERNEL_OUTPUT_NOT_READY");for(uint64_t i=0;i<BM;++i)for(uint64_t j=0;j<BN;++j)output[(t.row*BM+i)*N+t.column*BN+j]=w.shared[i*BN+j];
                need(stored.insert(o.task).second,"KERNEL_DUPLICATE_STORE");w.c_busy=w.c_ready=false;w.shared.clear();transferred+=bytes;
            } else if(o.kind=="task_done") {need(finished.insert(o.task).second,"KERNEL_DUPLICATE_COMPLETION");w.task=-1;w.acc.clear();}
            for(const auto& id:followers[o.id]) {need(remaining[id]>0,"KERNEL_DEPENDENCY_DOUBLE_RELEASE");if(--remaining[id]==0)transition.emitted_events.push_back(start(ops.at(id),now));}
        }
        std::ostringstream row;row<<"{\"id\":"<<quote(ev.event_id)<<",\"kind\":"<<quote(o.kind)<<",\"phase\":"<<quote(phase)<<",\"time_ps\":"<<now<<",\"worker\":"<<t.worker<<",\"task\":"<<t.id<<",\"k\":"<<o.k<<",\"slot\":"<<o.slot<<",\"slot_state\":"<<quote(b.state)<<",\"owner_task\":"<<b.task<<",\"owner_k\":"<<b.k<<",\"version\":"<<b.version<<",\"copy_done_mask\":"<<b.done<<",\"queue_wait_ps\":"<<waits[o.id]<<",\"resource\":"<<quote(resources[o.id])<<",\"dependencies\":[";
        bool comma=false;for(const auto& dep:ev.dependency_event_ids){if(comma)row<<',';comma=true;row<<quote(dep);}row<<"]}";timeline.push_back(row.str());return transition;
      } catch(const std::exception& error) {
        failure_detail=error.what();failure_event=e.event.event_id;
        DesTransition failed;
        failed.result=contract_fail_closed(ErrorCategory::ContractViolation,error.what(),error.what());
        return failed;
      }
    };
    const auto result=options.checkpoint.empty()?DeterministicDesKernel().run(config,initial,handler):
                                              DeterministicDesKernel().resume(config,snapshot.des,handler);
    snapshot.des=result.checkpoint;snapshot.state.remaining=remaining;
    std::string archive;
    bool all_free=true;for(const auto& w:state){all_free=all_free && w.task==-1 && !w.c_busy;for(const auto& b:w.buffers)all_free=all_free && b.state=="free";}
    const bool complete=result.completed() && completed_ops==ops.size() && finished.size()==tasks.size() && acquisitions==releases && all_free;
    if(options.save_checkpoint && (complete || result.termination==DesTermination::BoundaryReached)) archive=checkpoint_encode(snapshot);
    std::ostringstream out;out<<"{\"schema_version\":\"tilesim.tilelang_kernel_result.v1\",\"completed\":"<<(complete?"true":"false")<<",\"termination\":"<<quote(complete?"completed":result.completed()?"unresolved_operation_dependencies":to_string(result.termination))<<",\"source_sha256\":"<<quote(source_sha)<<",\"source_selected\":"<<quote(parsed.selected)<<",\"mapping_group_size\":"<<group<<",\"claim_scope\":\"cpu_source_semantics_and_synthetic_consistency\",\"cost_scope\":\"declared_uncalibrated_not_compiled_gpu_timing\",\"completion_time_ps\":"<<result.logical_time_ps<<",\"tasks_completed\":"<<finished.size()<<",\"operations_completed\":"<<completed_ops<<",\"committed_events\":"<<result.committed_events.size()<<",\"transferred_bytes\":"<<transferred<<",\"flops\":"<<flops<<",\"acquisitions\":"<<acquisitions<<",\"releases\":"<<releases<<",\"all_buffers_free\":"<<(all_free?"true":"false")<<",\"errors\":[";
    bool comma=false;for(const auto& error:result.result.errors){if(comma)out<<',';comma=true;out<<"{\"code\":"<<quote(error.code)<<",\"message\":"<<quote(error.message)<<'}';}
    out<<"],\"restored_events\":"<<restored_events<<",\"executed_events_this_run\":"<<executed_events<<",\"output_valid\":"<<(complete?"true":"false")<<",\"semantic_error\":"<<quote(failure_detail)<<",\"failure_event\":"<<quote(failure_event)<<",\"output\":[";comma=false;for(const auto n:output){if(comma)out<<',';comma=true;out<<n;}out<<"],\"timeline\":[";comma=false;for(const auto& row:timeline){if(comma)out<<',';comma=true;out<<row;}out<<"]}";return {out.str(),archive};
}
std::string execute_tilelang_kernel_program(const std::string& text) {
    return run_tilelang_kernel_program(text).report;
}
}
