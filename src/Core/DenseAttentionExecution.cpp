#include "Core/AttentionWindow.h"
#include "Core/DenseModelExecution.h"
#include "Core/FlashDecodeWorkload.h"
#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace TileSim::Core {
std::vector<FragmentResourceIntent>
build_attention_des(const DenseExecutionProfile &p, const Runtime::ModelExecutionCall &call,
                    const std::map<std::string, S1RuntimeRequest> &requests,
                    const std::string &prefix, const std::string &predecessor) {
    validate_dense_execution_profile(p);
    const auto &a = p.attention_des;
    if (!a.enabled || call.request_ids.empty() || predecessor.empty())
        throw std::runtime_error("ATTENTION_DES_INPUT_INVALID");
    const auto &owner = call.request_ids.front();
    const auto tp = requests.at(owner).participants.size();
    if (!tp || p.attention_heads % tp || p.kv_heads % tp)
        throw std::runtime_error("ATTENTION_DES_TP_INVALID");
    const auto heads = p.attention_heads / tp, kv_heads = p.kv_heads / tp;
    const auto d = p.attention_head_dimension();
    const auto exact = [](long double x) -> uint64_t {
        if (!std::isfinite(x) || x < 0 || x > 9007199254740991.L)
            throw std::runtime_error("ATTENTION_DES_DEMAND_OVERFLOW");
        return static_cast<uint64_t>(std::ceil(x));
    };
    // Aggregate modeled scratch storage for one TP rank, not an SM hardware claim.
    const long double q = a.query_tile_tokens, k = a.key_tile_tokens;
    const auto scratch =
        exact(q * heads * d * (p.element_bytes + 4) +
              a.buffer_slots * (2 * k * kv_heads * d * p.element_bytes + q * k * heads * 4));
    if (scratch > a.buffer_capacity_bytes)
        throw std::runtime_error("ATTENTION_DES_BUFFER_CAPACITY: partition exceeds scratch budget");
    std::vector<FragmentResourceIntent> out;
    std::string last = predecessor;
    bool launch = true;
    const auto stage = [&](const std::string &data_owner, const std::string &name,
                           S4::DeviceTaskKind kind, long double flops, long double bytes,
                           const std::vector<std::string> &dependencies, uint64_t begin,
                           uint64_t end, uint64_t m, uint64_t n, uint64_t inner,
                           bool scalar) -> std::string {
        if (out.size() >= 1000000)
            throw std::runtime_error("ATTENTION_DES_FRAGMENT_BUDGET");
        FragmentResourceIntent v;
        auto &f = v.fragment;
        f.fragment_id = call.call_id + "::" + prefix + "attention::" + std::to_string(out.size());
        f.request_id = owner; // Shared resource ownership is distinct from tensor ownership.
        f.data_request_id = data_owner;
        f.model_execution_call_id = call.call_id;
        f.partition_reference =
            p.model_revision +
            (p.attention_window_tokens ? "::window" + std::to_string(p.attention_window_tokens)
                                       : "") +
            "::attention_blocked_causal_v1::q" + std::to_string(a.query_tile_tokens) + "::k" +
            std::to_string(a.key_tile_tokens) + "::slots" + std::to_string(a.buffer_slots);
        f.local_partition_id = name;
        f.operation_kind = name;
        f.modeling_granularity = "tile";
        f.completion_condition = "all_resources_completed";
        f.data_begin_token = begin;
        f.data_end_token = end;
        f.dependency_fragment_ids = dependencies;
        S4::DeviceResourceTask t;
        t.task_id = f.fragment_id + "::device";
        t.request_id = owner;
        t.fragment_id = f.fragment_id;
        t.model_execution_call_id = call.call_id;
        t.kind = kind;
        t.operation_kind = name;
        t.flop_count = static_cast<double>(exact(flops));
        t.scalar_flops = scalar ? t.flop_count : 0;
        t.memory_bytes = exact(bytes);
        t.shape = {m, std::max<uint64_t>(1, n)};
        t.matrix_m = m;
        t.matrix_n = n;
        t.matrix_k = inner;
        t.kernel_family = scalar || kind == S4::DeviceTaskKind::Memory ? "elementwise" : "matmul";
        t.matrix_batch_count = t.kernel_family == "matmul" ? heads : 1;
        // Stage shape cannot match a whole-operator calibration key.
        t.kernel_key = f.partition_reference + "::batched_heads_v1::" + name;
        t.kernel_key += call.phase == Runtime::ModelCallPhase::Prefill ? "/prefill" : "/decode";
        if (p.attention_window_tokens)
            t.kernel_key += "/window" + std::to_string(p.attention_window_tokens);
        t.kernel_key += "/tp";
        t.kernel_key += std::to_string(tp);
        t.kernel_key += "/heads";
        t.kernel_key += std::to_string(heads);
        t.kernel_key += "/kvheads";
        t.kernel_key += std::to_string(kv_heads);
        t.kernel_key += "/d";
        t.kernel_key += std::to_string(d);
        t.kernel_key += "/n";
        t.kernel_key += std::to_string(n);
        t.kernel_key += "/k";
        t.kernel_key += std::to_string(inner);
        t.kernel_size = m;
        t.stream_id =
            kind == S4::DeviceTaskKind::Memory ? "attention_load_store" : "attention_compute";
        t.charge_launch_overhead = launch;
        launch = false;
        v.device_task = t;
        auto id = f.fragment_id;
        out.push_back(std::move(v));
        return id;
    };
    for (const auto &id : call.request_ids) {
        const auto &r = requests.at(id);
        const auto begin = call.token_begin.at(id), end = call.token_end.at(id);
        if (end <= begin)
            throw std::runtime_error("ATTENTION_DES_EMPTY_WINDOW");
        const bool prefill = call.phase == Runtime::ModelCallPhase::Prefill;
        const auto context = prefill ? end : r.prompt_tokens + begin;
        const auto query_start = prefill ? begin : context - (end - begin);
        for (uint64_t offset = 0; offset < end - begin; offset += a.query_tile_tokens) {
            const auto qb = query_start + offset;
            const auto qe = qb + std::min(a.query_tile_tokens, end - begin - offset);
            const auto rows = qe - qb;
            auto tag = prefix;
            tag += "attention/";
            tag += id;
            tag += "/q" + std::to_string(qb) + "/";
            const auto query = stage(id, tag + "read_q", S4::DeviceTaskKind::Memory, 0,
                                     static_cast<long double>(rows) * heads * d * p.element_bytes,
                                     {last}, qb, qe, rows, heads * d, 1, true);
            std::vector<std::string> released;
            std::string accumulated = query;
            for (uint64_t kb = attention_window_begin(qb, p.attention_window_tokens); kb < qe;
                 kb += a.key_tile_tokens) {
                const auto ke = std::min(qe, kb + a.key_tile_tokens);
                const auto cols = ke - kb;
                // Exact causal pairs for this rectangle, including a partial diagonal.
                long double pairs = 0;
                for (uint64_t row = qb; row < qe; ++row)
                    if (row >= kb) {
                        const auto lo =
                            std::max(kb, attention_window_begin(row, p.attention_window_tokens));
                        const auto hi = std::min(row + 1, ke);
                        if (hi > lo)
                            pairs += hi - lo;
                    }
                const auto block = released.size();
                std::vector<std::string> ready = {query};
                if (block >= a.buffer_slots)
                    ready.push_back(released[block - a.buffer_slots]);
                const auto kt = tag + "k" + std::to_string(kb) + "/";
                const auto read = stage(id, kt + "read_kv", S4::DeviceTaskKind::Memory, 0,
                                        2.L * cols * kv_heads * d * p.element_bytes, ready, qb, qe,
                                        rows, cols, d, true);
                const auto qk =
                    stage(id, kt + "qk", S4::DeviceTaskKind::Compute, 2 * pairs * heads * d, 0,
                          {read, accumulated}, qb, qe, rows, cols, d, false);
                const auto softmax = stage(id, kt + "online_softmax", S4::DeviceTaskKind::Compute,
                                           5 * pairs * heads, 0, {qk}, qb, qe, rows, cols, 1, true);
                accumulated =
                    stage(id, kt + "av", S4::DeviceTaskKind::Compute, 2 * pairs * heads * d, 0,
                          {softmax}, qb, qe, rows, d, cols, false);
                released.push_back(accumulated);
            }
            last = stage(id, tag + "write_output", S4::DeviceTaskKind::Memory, 0,
                         static_cast<long double>(rows) * heads * d * p.element_bytes,
                         {accumulated}, qb, qe, rows, heads * d, 1, true);
        }
    }
    return out;
}
std::vector<FragmentResourceIntent> build_flash_decode_dispatch(
    const DenseExecutionProfile &p,const Runtime::ModelExecutionCall &call,
    const std::map<std::string,S1RuntimeRequest> &requests,
    const std::string &prefix,const std::string &predecessor) {
    if(!p.decode_dispatch.enabled() || call.phase!=Runtime::ModelCallPhase::Decode || call.request_ids.empty())
        throw std::runtime_error("FLASH_DECODE_DISPATCH_CALL_SCOPE");
    const auto &d=p.decode_dispatch;
    uint64_t context=0;
    for(const auto &id:call.request_ids) {
        const auto &r=requests.at(id);
        const auto begin=call.token_begin.at(id),end=call.token_end.at(id);
        if(r.participants.size()!=1 || end<=begin || end-begin!=1 ||
           r.prompt_tokens>UINT64_MAX-begin)
            throw std::runtime_error("FLASH_DECODE_REQUIRES_HOMOGENEOUS_Q1_TP1");
        const auto local=r.prompt_tokens+begin;
        if(context && context!=local) throw std::runtime_error("FLASH_DECODE_MIXED_CONTEXT_UNSUPPORTED");
        context=local;
    }
    const auto columns=(context+d.page_tokens-1)/d.page_tokens;
    const auto plan=flash_decode_plan(p.attention_heads,p.kv_heads,p.attention_head_dimension(),
        call.request_ids.size(),context,d.page_tokens,columns,d.window_left,d.window_right,d.compute_units);
    if(plan.scratch_bytes>d.buffer_capacity_bytes)
        throw std::runtime_error("FLASH_DECODE_SCRATCH_CAPACITY");
    const auto &owner=call.request_ids.front();
    const auto begin=call.token_begin.at(owner),end=call.token_end.at(owner);
    const auto batch=call.request_ids.size();
    const long double useful_pairs=static_cast<long double>(batch)*p.attention_heads*context;
    std::vector<FragmentResourceIntent> out;
    std::string last=predecessor;
    const auto emit=[&](const std::string &part) {
        FragmentResourceIntent v;auto &f=v.fragment;
        f.fragment_id=call.call_id+"::"+prefix+"attention/flash_v262/"+part;
        f.request_id=f.data_request_id=owner;f.model_execution_call_id=call.call_id;
        f.batch_id=call.batch_id;f.iteration_id=call.iteration_id;
        f.operation_kind=f.local_partition_id=prefix+"attention/flash_v262/"+part;
        f.partition_reference="vllm_flash_attn_v262_paged16_d128/active_extent_v1";
        f.modeling_granularity="operator";f.completion_condition="all_resources_completed";
        f.dependency_fragment_ids={last};f.data_begin_token=begin;f.data_end_token=end;
        S4::DeviceResourceTask t;t.task_id=f.fragment_id+"::device";t.request_id=owner;
        t.fragment_id=f.fragment_id;t.model_execution_call_id=call.call_id;
        t.kind=S4::DeviceTaskKind::ComputeAndMemory;t.operation_kind=f.operation_kind;
        t.kernel_family="attention_splitkv_"+part;
        t.kernel_size=context-1;t.shape={batch*p.attention_heads,128};
        t.stream_id="homogeneous_tp_group";t.kernel_variant_dtype=d.dtype;
        const auto variant="flash_v262_d128/packed"+std::to_string(plan.grouped_queries)+
            "/causal"+std::to_string(plan.causal_kernel)+"/splits"+std::to_string(plan.splits)+"/"+part;
        // A curve is bound to the launched variant, not just the logical context.
        // Unqualified legacy keys cannot establish whether they measured BF16 or FP16.
        t.kernel_key="flash-decode-v262-issued-v1/"+variant+"/dtype-"+d.dtype+"/b"+std::to_string(batch)+
            "/qh"+std::to_string(p.attention_heads)+"/kvh"+std::to_string(p.kv_heads)+
            "/columns"+std::to_string(columns)+"/sm"+std::to_string(d.compute_units);
        if(part=="partial") {
            const auto key_blocks = (context + 127) / 128;
            const long double issued_pairs = static_cast<long double>(batch) * plan.effective_heads * 64 * 128 * key_blocks;
            t.flop_count = static_cast<double>(4 * 128 * issued_pairs + 5 * useful_pairs);
            t.scalar_flops=static_cast<double>(5*useful_pairs);t.memory_bytes=plan.partial_bytes;
            t.attention_blocks=plan.partial_blocks;
            // Report the useful matrix geometry alongside the issued arithmetic.
            // Scalar softmax uses the unpadded request context.
            t.matrix_m=plan.effective_queries;t.matrix_n=context;t.matrix_k=128;
            t.matrix_batch_count=2*batch*plan.effective_heads;
        } else {
            t.flop_count=t.scalar_flops=static_cast<double>(plan.combine_flops);
            t.memory_bytes=plan.combine_bytes;t.attention_blocks=plan.combine_blocks;
        }
        f.tensor_shape=t.shape;f.tensor_offset={0,0};f.tensor_extent=t.shape;
        v.device_task=t;last=f.fragment_id;out.push_back(std::move(v));
    };
    emit("partial");
    if(plan.combine_blocks) {
        emit("combine");
        out.front().buffer_outputs={{"flash_decode_v262/shared_scratch",plan.scratch_bytes,
                                     {out.back().fragment.fragment_id}}};
    }
    return out;
}
} // namespace TileSim::Core
