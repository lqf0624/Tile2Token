#include "Core/TileLangModelExecution.h"
#include "Core/CalibrationProfileJson.h"
#include "Core/TextSupport.h"
#include <optional>
#include <cmath>
#include "Core/Sha256.h"
#include <algorithm>
#include <set>
#include <stdexcept>
#include <sstream>
namespace TileSim::Core {
namespace {
void need(bool b, const std::string &why) {
    if (!b)
        throw std::runtime_error(why);
}
struct SourceCosts {
    std::string id, asset, asset_sha, mode, source, run, generation, service_origin;
    std::map<std::string, uint64_t> service, coordinates;
    bool coordinate_schema=false;
};
void fields(const JsonObject &o, const std::set<std::string> &keys) {
    need(o.size() == keys.size(), "SOURCE_COST_FIELDS_INVALID");
    for (const auto &[key, value] : o) {
        (void)value;
        need(keys.count(key), "SOURCE_COST_FIELDS_INVALID");
    }
}
std::optional<SourceCosts> source_costs(const DenseExecutionProfile &p,
                                      const TileLangSelection &s, const TileLangProgram &g) {
    if (s.cost_profile.empty()) return std::nullopt;
    const auto root = JsonParser(s.cost_profile).parse().as_object();
    const auto schema=get_string(root,"schema_version");
    const bool coordinate_schema=schema=="tilesim.source-kernel-cost.v2";
    need(coordinate_schema || schema=="tilesim.source-kernel-cost.v1", "SOURCE_COST_SCHEMA_UNSUPPORTED");
    std::set<std::string> keys={"schema_version", "profile_id", "source_sha256", "program_sha256", "lowering_version",
        "device_profile_id", "dtype", "model_id", "model_revision", "phase", "shape", "device", "evidence", "service_ps"};
    if(coordinate_schema)keys.insert("operation_points");
    fields(root,keys);
    need(get_string(root,"source_sha256") == g.source_sha &&
         get_string(root,"program_sha256") == Core::sha256_content(s.program) &&
         get_string(root,"lowering_version") == "strict_source_ast_declared_async_ring_v1",
         "SOURCE_COST_SOURCE_OR_LOWERING_MISMATCH");
    need(get_string(root,"device_profile_id") == p.device_profile_id &&
         get_string(root,"dtype") == p.tilelang_model_dtype &&
         get_string(root,"model_id") == p.model_id &&
         get_string(root,"model_revision") == p.model_revision &&
         get_string(root,"phase") == s.phase, "SOURCE_COST_TARGET_MISMATCH");
    const auto &shape = root.at("shape").as_object();
    const std::map<std::string,uint64_t> expected = {{"M",g.M},{"N",g.N},{"K",g.K},
        {"BM",g.BM},{"BN",g.BN},{"BK",g.BK},{"stages",g.stages},
        {"workers",g.workers},{"threads",g.threads},{"group",g.group}};
    need(shape.size() == expected.size(), "SOURCE_COST_SHAPE_MISMATCH");
    for (const auto &[key,value] : expected)
        need(shape.count(key) && shape.at(key).is_number() && shape.at(key).as_number() == static_cast<double>(value),
             "SOURCE_COST_SHAPE_MISMATCH");
    const auto &device = root.at("device").as_object();
    fields(device,{"peak_tflops","memory_bandwidth_GBps","launch_overhead_ps","device_memory_bytes"});
    need(get_number(device,"peak_tflops") == p.peak_tflops &&
         get_number(device,"memory_bandwidth_GBps") == p.memory_bandwidth_GBps &&
         get_number(device,"launch_overhead_ps") == static_cast<double>(p.launch_overhead_ps) &&
         get_number(device,"device_memory_bytes") == static_cast<double>(p.device_memory_bytes), "SOURCE_COST_DEVICE_MISMATCH");
    const auto &e = root.at("evidence").as_object();
    auto evidence_fields=std::set<std::string>{"asset_id","asset_sha256","source_mode","source_id","physical_run_id",
              "calibration_level","allowed_claim_scope"};
    const bool classified=e.count("generation_method") || e.count("observed_fields") || e.count("inferred_fields");
    if(classified)evidence_fields.insert({"generation_method","observed_fields","inferred_fields"});
    fields(e,evidence_fields);
    SourceCosts out;
    out.id=get_string(root,"profile_id");out.asset=get_string(e,"asset_id");
    out.asset_sha=get_string(e,"asset_sha256");out.mode=get_string(e,"source_mode");
    out.source=get_string(e,"source_id");out.run=get_string(e,"physical_run_id");
    // Legacy synthetic points remain reproducible with explicitly unknown method;
    // real observations must classify their timing field before consumption.
    need(classified || out.mode=="synthetic_trace", "SOURCE_COST_PROVENANCE_REQUIRED");
    out.generation=classified?get_string(e,"generation_method"):"unspecified_legacy_synthetic_source";
    out.service_origin="inferred";
    if(classified) {
        need(!out.generation.empty() && out.generation.size()<=1024,"SOURCE_COST_PROVENANCE_REQUIRED");
        const auto observed=get_string_array(e,"observed_fields"), inferred=get_string_array(e,"inferred_fields");
        const auto valid=[](const auto &names) {
            return names.size()<=1 && (names.empty() || names.front()=="service_ps");
        };
        need(valid(observed) && valid(inferred) && observed.size()+inferred.size()==1,
             "SOURCE_COST_FIELD_CLASSIFICATION_INVALID");
        out.service_origin=observed.empty()?"inferred":"observed";
    }
    need(!out.id.empty() && out.id.size()<=256 && !out.asset.empty() && !out.source.empty() && !out.run.empty() &&
         out.asset_sha.size()==64 && out.asset_sha.find_first_not_of("0123456789abcdef")==std::string::npos &&
         (out.mode=="real_trace" || out.mode=="synthetic_trace" || out.mode=="compatibility_harness_trace"), "SOURCE_COST_EVIDENCE_INVALID");
    // Metadata is not an authenticated CA-1 decision. Raw real observations may
    // supply costs, but cannot promote themselves to calibrated/held-out claims.
    need(get_string(e,"calibration_level")=="uncalibrated" && get_string(e,"allowed_claim_scope")==
         (out.mode=="real_trace" ? "awaiting_calibration" : "synthetic_consistency"),
         "SOURCE_COST_CLAIM_PROMOTION_UNSUPPORTED");
    std::set<std::string> kinds;
    for (const auto &[id,op] : g.ops) { (void)id; kinds.insert(op.kind); }
    const auto &cost = root.at("service_ps").as_object();fields(cost,kinds);
    for (const auto &[kind,value] : cost) {
        need(value.is_number() && std::isfinite(value.as_number()) && value.as_number()>=1 &&
             value.as_number()<=1000000000. && std::floor(value.as_number())==value.as_number(),
             "SOURCE_COST_SERVICE_INVALID");
        out.service[kind]=static_cast<uint64_t>(value.as_number());
    }
    out.coordinate_schema=coordinate_schema;
    if(coordinate_schema) {
        const auto &points=root.at("operation_points").as_array();
        need(!points.empty() && points.size()<=g.ops.size(), "SOURCE_COST_COORDINATE_COVERAGE_INVALID");
        for(const auto &value:points) {
            const auto &point=value.as_object();
            fields(point,{"operation_id","tensor_offset","tensor_extent","reduction_begin","reduction_end","service_ps"});
            const auto id=get_string(point,"operation_id");
            need(g.ops.count(id), "SOURCE_COST_COORDINATE_OPERATION_UNKNOWN");
            const auto &op=g.ops.at(id);const auto &tile=g.tasks.at(op.task);
            const auto vector_matches=[&](const char *key,uint64_t a,uint64_t b) {
                const auto &v=point.at(key).as_array();
                return v.size()==2 && v[0].is_number() && v[1].is_number() &&
                    v[0].as_number()==static_cast<double>(a) && v[1].as_number()==static_cast<double>(b);
            };
            need(vector_matches("tensor_offset",tile.row*g.BM,tile.column*g.BN) &&
                 vector_matches("tensor_extent",g.BM,g.BN) &&
                 point.at("reduction_begin").is_number() && point.at("reduction_end").is_number() &&
                 point.at("reduction_begin").as_number()==static_cast<double>(op.k*g.BK) &&
                 point.at("reduction_end").as_number()==static_cast<double>((op.k+1)*g.BK),
                 "SOURCE_COST_COORDINATE_SCOPE_MISMATCH");
            const auto &time=point.at("service_ps");
            need(time.is_number() && std::isfinite(time.as_number()) && time.as_number()>=1 &&
                 time.as_number()<=1000000000. && std::floor(time.as_number())==time.as_number(),
                 "SOURCE_COST_SERVICE_INVALID");
            need(out.coordinates.emplace(id,static_cast<uint64_t>(time.as_number())).second,
                 "SOURCE_COST_COORDINATE_DUPLICATE");
        }
    }
    return out;
}
DenseExecutionProfile rank_cost_target(const DenseExecutionProfile &p, const std::string &rank) {
    need(p.device_placements.count(rank), "SOURCE_RANK_COST_PLACEMENT_UNKNOWN");
    const auto &device=p.device_placements.at(rank);
    DenseExecutionProfile target;
    target.model_id=p.model_id;target.model_revision=p.model_revision;
    target.tilelang_model_dtype=p.tilelang_model_dtype;target.device_profile_id=device.profile_id;
    target.peak_tflops=device.peak_tflops;target.memory_bandwidth_GBps=device.memory_bandwidth_GBps;
    target.launch_overhead_ps=device.launch_overhead_ps;target.device_memory_bytes=device.device_memory_bytes;
    return target;
}
void apply_cost(S4::DeviceResourceTask &task, const SourceCosts &cost, const TileLangOp &op) {
    const auto point=cost.coordinates.find(op.id);
    task.declared_service_ps=point==cost.coordinates.end()?cost.service.at(op.kind):point->second;
    task.source_cost_schema=cost.coordinate_schema?"tilesim.source-kernel-cost.v2":"";
    task.source_cost_point_id=point==cost.coordinates.end()?"":op.id;
    task.source_cost_profile_id=cost.id;task.source_cost_asset_id=cost.asset;
    task.source_cost_asset_sha256=cost.asset_sha;task.source_cost_source_mode=cost.mode;
    task.source_cost_source_id=cost.source;task.source_cost_run_id=cost.run;
    task.source_cost_generation_method=cost.generation;task.source_cost_service_origin=cost.service_origin;
}
std::set<std::string> catalog(const DenseExecutionProfile &p, const std::string &op) {
    need(std::set<std::string>{"norm_qkv", "attention_output", "norm_gate_up", "activation_down",
                               "final_norm_lm_head"}
             .count(op),
         "TILELANG_MODEL_OPERATOR_NOT_FOUND_OR_UNSUPPORTED");
    if (op == "final_norm_lm_head")
        return {op};
    std::set<std::string> out;
    for (uint64_t i = 0; i < p.layers; ++i)
        out.insert("layer_" + std::to_string(i) + "::" + op);
    return out;
}
std::string pool(const TileLangSelection &s, uint64_t worker, const std::string &suffix) {
    return "tilelang/" + s.id + "/w" + std::to_string(worker) + "/" + suffix;
}
// Require the declared ring graph, not merely a plausible task count.
void graph(const TileLangProgram &p) {
    std::map<std::tuple<uint64_t, std::string, uint64_t>, std::string> ids;
    for (const auto &[id, o] : p.ops)
        ids[{o.task, o.kind, o.k}] = id;
    auto id = [&](uint64_t task, const std::string &k, uint64_t x = 0) {
        return ids.at({task, k, x});
    };
    auto deps = [&](uint64_t task, const std::string &k, uint64_t x,
                    std::vector<std::string> expected) {
        const auto &actual = p.ops.at(id(task, k, x)).deps;
        need(std::set<std::string>(actual.begin(), actual.end()) ==
                 std::set<std::string>(expected.begin(), expected.end()),
             "TILELANG_MODEL_SOURCE_DEPENDENCY_MISMATCH");
    };
    std::map<uint64_t, std::map<uint64_t, uint64_t>> tasks;
    for (const auto &t : p.tasks)
        need(tasks[t.worker].emplace(t.iteration, t.id).second, "TILELANG_MODEL_TASK_ORDER");
    for (const auto &[worker, ordered] : tasks) {
        (void)worker;
        std::string previous;
        uint64_t iter = 0;
        for (const auto &[iteration, task] : ordered) {
            need(iteration == iter++, "TILELANG_MODEL_TASK_ORDER");
            deps(task, "clear", 0,
                 previous.empty() ? std::vector<std::string>{}
                                  : std::vector<std::string>{previous});
            std::string last = id(task, "clear");
            std::vector<std::string> releases;
            for (uint64_t k = 0; k < p.kc; ++k) {
                auto acquire = std::vector<std::string>{id(task, "clear")};
                if (k >= p.stages)
                    acquire.push_back(id(task, "release", k - p.stages));
                deps(task, "acquire", k, acquire);
                deps(task, "copy_a", k, {id(task, "acquire", k)});
                deps(task, "copy_b", k, {id(task, "acquire", k)});
                deps(task, "ready", k, {id(task, "copy_a", k), id(task, "copy_b", k)});
                deps(task, "gemm", k, {id(task, "ready", k), last});
                last = id(task, "gemm", k);
                deps(task, "release", k, {last});
                releases.push_back(id(task, "release", k));
            }
            releases.push_back(last);
            deps(task, "epilogue", 0, releases);
            deps(task, "store", 0, {id(task, "epilogue")});
            deps(task, "task_done", 0, {id(task, "store")});
            previous = id(task, "task_done");
        }
    }
}
} // namespace
void validate_tilelang_model_config(const DenseExecutionProfile &p) {
    if (p.tilelang_kernels.empty()) {
        need(p.tilelang_model_dtype.empty(), "TILELANG_MODEL_DTYPE_WITHOUT_SELECTION");
        return;
    }
    need((p.tilelang_model_dtype == "float16" || p.tilelang_model_dtype == "bfloat16") && p.element_bytes == 2,
         "TILELANG_MODEL_DTYPE_UNSUPPORTED");
    need(!p.gemm_des.enabled && p.kernel_execution.operations.empty() &&
             (p.device_placements.empty() || p.explicit_rank_execution),
         "TILELANG_MODEL_BACKEND_COMBINATION_UNSUPPORTED");
    // Fixed TP1 P/D already binds the final placement before device submission and
    // gates Decode on physical KV handoff completion. Keep unimplemented distributed
    // source-cost/rank/output combinations rejected rather than silently approximated.
    if (!p.pd_prefill_device.empty()) {
        need(!p.explicit_rank_execution && p.pd_decode_devices.empty() &&
                 p.device_placements.empty(), "TILELANG_PD_DISTRIBUTED_COST_SCOPE_UNSUPPORTED");
        for (const auto &selection : p.tilelang_kernels)
            need(selection.rank_programs.empty() && selection.rank_cost_profiles.empty() &&
                     selection.output_policy == "operator_barrier",
                 "TILELANG_PD_OUTPUT_OR_RANK_SCOPE_UNSUPPORTED");
    }
    need(p.device_performance_profile_json.empty(), "TILELANG_MODEL_DV1_COST_SCOPE_UNSUPPORTED");
    need(p.tilelang_kernels.size() <= 64, "TILELANG_MODEL_SELECTION_BUDGET");
    std::set<std::string> selections, bindings;
    for (const auto &s : p.tilelang_kernels) {
        need(!s.id.empty() &&
                 s.id.find_first_not_of(
                     "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") ==
                     std::string::npos &&
                 selections.insert(s.id).second,
             "TILELANG_MODEL_SELECTION_ID");
        need(s.phase == "prefill" || s.phase == "decode", "TILELANG_MODEL_PHASE");
        need(s.output_policy == "operator_barrier" || s.output_policy == "tile_ready_allreduce",
             "TILELANG_OUTPUT_POLICY_UNSUPPORTED");
        need(s.output_policy == "operator_barrier" || s.operation == "attention_output" ||
                 s.operation == "activation_down", "TILELANG_OUTPUT_OPERATOR_UNSUPPORTED");
        if(p.moe_des.enabled)
            need(p.moe_des.execution_strategy=="vllm06_fused_tp1_v1" &&
                     s.operation=="attention_output" && s.output_policy=="operator_barrier",
                 "TILELANG_MOE_SOURCE_SCOPE_UNSUPPORTED");
        const auto allowed = catalog(p, s.operation);
        const auto requested = s.instances.empty()
                                   ? allowed
                                   : std::set<std::string>(s.instances.begin(), s.instances.end());
        need(!requested.empty() && (s.instances.empty() || requested.size() == s.instances.size()),
             "TILELANG_MODEL_EMPTY_OR_DUPLICATE_INSTANCE");
        const auto program = parse_tilelang_kernel_program(s.program);
        for (const auto &instance : requested) {
            need(allowed.count(instance), "TILELANG_MODEL_INSTANCE_NOT_FOUND");
            // Exact structural dispatch, never selection by observed service time.
            const auto shape = "/" + std::to_string(program.M) + "/" +
                               std::to_string(program.N) + "/" + std::to_string(program.K) +
                               "/" + program.dtype;
            need(bindings.insert((s.phase + "/").append(instance).append(shape)).second,
                 "TILELANG_MODEL_SELECTION_OVERLAP");
        }
        need(program.dtype==p.tilelang_model_dtype,"TILELANG_MODEL_SOURCE_DTYPE_MISMATCH");
        graph(program);
        if (!s.rank_programs.empty()) {
            need(p.explicit_rank_execution && s.rank_programs.size()==2,
                 "TILELANG_RANK_PROGRAM_COVERAGE_REQUIRED");
            // A single source point cannot cover two different program identities.
            need(s.cost_profile.empty(), "TILELANG_RANK_PROGRAM_COST_COMBINATION_UNSUPPORTED");
            if (!p.device_placements.empty()) {
                need(p.device_placements.size()==2,"SOURCE_RANK_COST_COVERAGE_REQUIRED");
                const auto &first=p.device_placements.begin()->second;
                for(const auto &[rank,device]:p.device_placements) {
                    need(s.rank_programs.count(rank),"TILELANG_RANK_PROGRAM_COVERAGE_REQUIRED");
                    need(device.peak_tflops==p.peak_tflops &&
                         device.memory_bandwidth_GBps==p.memory_bandwidth_GBps &&
                         device.launch_overhead_ps==p.launch_overhead_ps &&
                         device.device_memory_bytes==p.device_memory_bytes &&
                         device.copy_bandwidth_GBps==first.copy_bandwidth_GBps &&
                         device.kv_capacity_bytes==first.kv_capacity_bytes &&
                         kernel_efficiency_json(device.kernel_efficiency)==kernel_efficiency_json(p.kernel_efficiency),
                         "TILELANG_RANK_PROGRAM_HETEROGENEOUS_UNSUPPORTED");
                }
            }
            for (const auto &[rank,encoded] : s.rank_programs) {
                need(!rank.empty(), "TILELANG_RANK_PROGRAM_COVERAGE_REQUIRED");
                const auto local=parse_tilelang_kernel_program(encoded);
                need(local.dtype==p.tilelang_model_dtype,"TILELANG_MODEL_SOURCE_DTYPE_MISMATCH");
                graph(local);
                need(local.M==program.M && local.N==program.N && local.K==program.K,
                     "TILELANG_RANK_PROGRAM_LOGICAL_SHAPE_MISMATCH");
            }
        }
        need(s.output_admission_policy=="direct_v1" || s.output_admission_policy=="safe_window_v1",
             "TILELANG_OUTPUT_ADMISSION_POLICY_UNSUPPORTED");
        need(s.output_admission_policy=="direct_v1" || s.output_buffer_slots>0,
             "TILELANG_OUTPUT_ADMISSION_REQUIRES_CAPACITY");
        if(s.output_buffer_slots) {
            need(s.output_buffer_slots<=4096 && p.explicit_rank_execution && s.rank_programs.size()==2 &&
                 s.output_policy=="tile_ready_allreduce", "TILELANG_OUTPUT_BUFFER_SCOPE_UNSUPPORTED");
            const auto first=parse_tilelang_kernel_program(s.rank_programs.begin()->second);
            const auto order=[](const TileLangProgram &g) {
                std::map<uint64_t,std::pair<uint64_t,uint64_t>> result;
                for(const auto &t:g.tasks)result.emplace(t.tile,std::make_pair(t.row,t.column));
                return result;
            };
            const auto first_order=order(first);bool aligned=true;
            for(const auto &[rank,encoded]:s.rank_programs) {
                (void)rank;const auto g=parse_tilelang_kernel_program(encoded);
                // Parser/graph enforce monotone tile IDs per worker and its exact store dependencies.
                aligned=aligned && g.BM==first.BM && g.BN==first.BN && g.group==first.group &&
                    order(g)==first_order;
            }
            if(!aligned && s.output_admission_policy=="direct_v1")for(const auto &[rank,encoded]:s.rank_programs) {
                (void)rank;const auto g=parse_tilelang_kernel_program(encoded);
                std::map<uint64_t,uint64_t> outputs;
                for(const auto &t:g.tasks)outputs[t.worker]++;
                for(const auto &[worker,count]:outputs) {
                    (void)worker;need(s.output_buffer_slots>=count,
                                     "TILELANG_OUTPUT_BUFFER_CROSS_GRID_CAPACITY_UNSUPPORTED");
                }
            }
        }
        need(s.cost_profile.empty() || s.rank_cost_profiles.empty(), "SOURCE_RANK_COST_AMBIGUOUS");
        if(!s.rank_cost_profiles.empty() || !p.device_placements.empty()) {
            need(p.explicit_rank_execution && p.device_placements.size()==2 &&
                 s.rank_cost_profiles.size()==p.device_placements.size(), "SOURCE_RANK_COST_COVERAGE_REQUIRED");
            for(const auto &[rank,point]:s.rank_cost_profiles) {
                need(!point.empty(), "SOURCE_RANK_COST_POINT_REQUIRED");
                auto selection=s;selection.cost_profile=point;
                if(!s.rank_programs.empty()) {
                    need(s.rank_programs.count(rank),"TILELANG_RANK_PROGRAM_COVERAGE_REQUIRED");
                    selection.program=s.rank_programs.at(rank);
                }
                (void)source_costs(rank_cost_target(p,rank),selection,
                                  parse_tilelang_kernel_program(selection.program));
            }
        } else (void)source_costs(p,s,program);
    }
}
void apply_tilelang_rank_costs(const DenseExecutionProfile &p, std::vector<FragmentResourceIntent> &plan) {
    std::map<std::string,const TileLangSelection*> selections;
    for(const auto &s:p.tilelang_kernels) selections.emplace(s.id,&s);
    std::map<std::pair<std::string,std::string>,TileLangProgram> programs;
    std::map<std::pair<std::string,std::string>,std::string> program_hashes;
    std::map<std::pair<std::string,std::string>,SourceCosts> cache;
    for(auto &intent:plan) {
        if(!intent.device_task || intent.device_task->source_selection_id.empty()) continue;
        auto &task=*intent.device_task;
        const auto &selection=*selections.at(task.source_selection_id);
        if(selection.rank_cost_profiles.empty()) continue;
        need(selection.rank_cost_profiles.count(task.placement_id), "SOURCE_RANK_COST_COVERAGE_REQUIRED");
        const auto key=std::make_pair(selection.id,task.placement_id);
        if(!cache.count(key)) {
            auto scoped=selection;scoped.cost_profile=selection.rank_cost_profiles.at(task.placement_id);
            if(!selection.rank_programs.empty()) {
                need(selection.rank_programs.count(task.placement_id),"TILELANG_RANK_PROGRAM_COVERAGE_REQUIRED");
                scoped.program=selection.rank_programs.at(task.placement_id);
            }
            programs.emplace(key,parse_tilelang_kernel_program(scoped.program));
            program_hashes.emplace(key,Core::sha256_content(scoped.program));
            const auto cost=source_costs(rank_cost_target(p,task.placement_id),scoped,programs.at(key));
            need(cost.has_value(), "SOURCE_RANK_COST_POINT_REQUIRED");
            cache.emplace(key,*cost);
        }
        const auto &program=programs.at(key);
        need(task.source_program_sha256==program_hashes.at(key) &&
             task.source_kernel_sha256==program.source_sha && program.ops.count(task.source_operation_id),
             "SOURCE_RANK_COST_FRAGMENT_SCOPE_MISMATCH");
        const auto &op=program.ops.at(task.source_operation_id);
        const auto &tile=program.tasks.at(op.task);
        need(task.source_operation_kind==op.kind && task.matrix_m==program.BM &&
             task.matrix_n==program.BN && task.matrix_k==program.BK &&
             intent.fragment.tensor_shape==std::vector<uint64_t>{program.M,program.N} &&
             intent.fragment.tensor_offset==std::vector<uint64_t>{tile.row*program.BM,tile.column*program.BN} &&
             intent.fragment.tensor_extent==std::vector<uint64_t>{program.BM,program.BN} &&
             task.reduction_begin==op.k*program.BK && task.reduction_end==(op.k+1)*program.BK,
             "SOURCE_RANK_COST_FRAGMENT_SCOPE_MISMATCH");
        apply_cost(task,cache.at(key),op);
    }
}
std::string validate_tilelang_selection_consumption(
    const DenseExecutionProfile &p, const std::vector<ResourceOperationRecord> &operations) {
    std::map<std::string, std::set<std::string>> used_operations;
    std::set<std::string> used_bindings;
    std::map<std::string, const TileLangSelection*> selections;
    for(const auto &selection:p.tilelang_kernels)selections.emplace(selection.id,&selection);
    for(const auto &operation:operations) {
        const auto id=operation.attributes.find("source_selection_id");
        if(id==operation.attributes.end())continue;
        need(selections.count(id->second),"TILELANG_MODEL_SELECTION_IDENTITY_UNKNOWN");
        used_operations[id->second].insert(operation.contract.operation_id);
        const auto instance=operation.attributes.find("source_operator_instance");
        if(instance!=operation.attributes.end())
            used_bindings.insert(selections.at(id->second)->phase+"/"+instance->second);
    }
    bool has_variants=false;std::map<std::string,size_t> binding_counts;
    for(const auto &selection:p.tilelang_kernels) {
        const auto instances=selection.instances.empty()?catalog(p,selection.operation):
            std::set<std::string>(selection.instances.begin(),selection.instances.end());
        for(const auto &instance:instances)has_variants=(++binding_counts[selection.phase+"/"+instance]>1)||has_variants;
        if(!used_operations[selection.id].empty())continue;
        // An unused exact-shape candidate is legitimate only when each of its
        // semantic bindings really ran through another exact-shape source program.
        for(const auto &instance:instances)
            need(used_bindings.count(selection.phase+"/"+instance),
                 "TILELANG_MODEL_SELECTION_UNCONSUMED:"+selection.id);
    }
    // Preserve existing single-shape evidence byte-for-byte.
    if(!has_variants)return {};
    std::ostringstream out;out<<"{\"selection_rule\":\"exact_workload_shape\",\"selections\":[";bool comma=false;
    for(const auto &selection:p.tilelang_kernels) {
        const auto program=parse_tilelang_kernel_program(selection.program);
        if(comma)out<<',';
        comma=true;
        out<<"{\"selection_id\":\""<<escape_json_string(selection.id)<<"\",\"program_sha256\":\""<<Core::sha256_content(selection.program)
           <<"\",\"phase\":\""<<selection.phase<<"\",\"dtype\":\""<<program.dtype<<"\",\"shape\":["<<program.M<<','<<program.N<<','<<program.K
           <<"],\"operation_count\":"<<used_operations[selection.id].size()<<",\"status\":\""
           <<(used_operations[selection.id].empty()?"available_but_unused":"executed")<<"\"}";
    }
    out<<"]}";return out.str();
}
std::map<std::string, uint64_t> tilelang_buffer_capacities(const DenseExecutionProfile &p, uint64_t ranks,
    const std::vector<std::string> &participants) {
    const bool distinct=std::any_of(p.tilelang_kernels.begin(),p.tilelang_kernels.end(),
        [](const auto &s){return !s.rank_programs.empty();});
    if (distinct) {
        need(p.explicit_rank_execution && ranks==2 && participants.size()==2 && participants[0]!=participants[1],
             "TILELANG_RANK_PROGRAM_COVERAGE_REQUIRED");
        std::map<std::string,uint64_t> capacities;
        for(size_t rank=0;rank<participants.size();++rank) {
            auto local=p;local.explicit_rank_execution=false;
            for(auto &s:local.tilelang_kernels) if(!s.rank_programs.empty()) {
                need(s.rank_programs.count(participants[rank]),"TILELANG_RANK_PROGRAM_COVERAGE_REQUIRED");
                s.program=s.rank_programs.at(participants[rank]);s.rank_programs.clear();
            }
            for(const auto &[id,n]:tilelang_buffer_capacities(local))
                capacities.emplace("rank"+std::to_string(rank)+"/"+id,n);
        }
        return capacities;
    }
    std::map<std::string, uint64_t> out;
    for (const auto &s : p.tilelang_kernels) {
        const auto g = parse_tilelang_kernel_program(s.program);
        for (uint64_t w = 0; w < g.workers; ++w) {
            out.emplace(pool(s, w, "acc"), g.BM * g.BN * 4);
            if(s.output_buffer_slots)out.emplace(pool(s,w,"output"),s.output_buffer_slots*g.BM*g.BN*2);
            for (uint64_t slot = 0; slot < g.stages; ++slot)
                out.emplace(pool(s, w, "slot" + std::to_string(slot)),
                            2 * (g.BM * g.BK + g.BK * g.BN));
        }
    }
    if (!p.explicit_rank_execution || out.empty()) return out;
    need(ranks >= 1 && ranks <= 2, "TILELANG_MODEL_EXPLICIT_RANK_SCOPE_UNSUPPORTED");
    std::map<std::string, uint64_t> placed;
    for (uint64_t rank = 0; rank < ranks; ++rank)
        for (const auto &[id, capacity] : out)
            placed.emplace("rank" + std::to_string(rank) + "/" + id, capacity);
    return placed;
}
std::vector<FragmentResourceIntent>
expand_tilelang_model_kernels(const DenseExecutionProfile &p,
                              const Runtime::ModelExecutionCall &call,
                              const std::vector<FragmentResourceIntent> &in) {
    std::vector<FragmentResourceIntent> out;
    std::map<std::string, std::vector<std::string>> aliases;
    // These descriptors refer to committed global-memory stores, not live accumulator leases.
    // Each consumer is created before execution; readiness is determined only by DES completion.
    struct OutputSlice { Execution::ExecutionFragment producer; uint64_t bytes; };
    std::map<std::string, std::vector<OutputSlice>> pending_outputs;
    const std::string phase = call.phase == Runtime::ModelCallPhase::Prefill ? "prefill" : "decode";
    for (const auto &base : in) {
        std::vector<std::string> ready;
        for (const auto &dep : base.fragment.dependency_fragment_ids) {
            need(aliases.count(dep), "TILELANG_MODEL_PARENT_MISSING");
            const auto &ids = aliases.at(dep);
            ready.insert(ready.end(), ids.begin(), ids.end());
        }
        auto &terminal = aliases[base.fragment.fragment_id];
        const TileLangSelection *selected = nullptr;
        size_t scoped_candidates = 0;
        for (const auto &s : p.tilelang_kernels)
            if (s.phase == phase &&
                (s.instances.empty()
                     ? catalog(p, s.operation).count(base.fragment.operation_kind)
                     : std::find(s.instances.begin(), s.instances.end(),
                                 base.fragment.operation_kind) != s.instances.end())) {
                ++scoped_candidates;
                // Keep the legacy malformed/fused-task errors for a single shape.
                need(base.device_task && base.device_task->kernel_family == "matmul" &&
                         base.fragment.modeling_granularity == "operator", "TILELANG_MODEL_NOT_GEMM");
                const auto &task = *base.device_task;
                need(task.scalar_flops == 0 && task.matrix_batch_count == 1,
                     "TILELANG_MODEL_FUSED_OR_BATCH_UNSUPPORTED");
                const auto program = parse_tilelang_kernel_program(s.program);
                if(task.matrix_m != program.M || task.matrix_n != program.N || task.matrix_k != program.K)
                    continue;
                need(!selected, "TILELANG_MODEL_SELECTION_OVERLAP");
                selected = &s;
            }
        if(scoped_candidates && !selected)
            throw std::runtime_error(scoped_candidates == 1 ? "TILELANG_MODEL_SHAPE_OR_WORK_MISMATCH" :
                                                               "TILELANG_MODEL_SHAPE_NOT_COVERED");
        if (!selected) {
            if (base.collective_operation && base.fragment.dependency_fragment_ids.size() == 1 &&
                pending_outputs.count(base.fragment.dependency_fragment_ids.front())) {
                const auto parent = base.fragment.dependency_fragment_ids.front();
                const auto &slices = pending_outputs.at(parent);
                uint64_t total = 0;
                for (const auto &slice : slices) total += slice.bytes;
                need(base.collective_operation->collective_type == "allreduce" &&
                         total == base.collective_operation->message_bytes,
                     "TILELANG_OUTPUT_COLLECTIVE_SHAPE_MISMATCH");
                for (size_t i = 0; i < slices.size(); ++i) {
                    const auto &slice = slices[i];
                    auto v = base;
                    auto &f = v.fragment;
                    const auto suffix = "/output_slice" + std::to_string(i);
                    f.fragment_id += suffix; f.local_partition_id += suffix;
                    f.modeling_granularity = "tile";
                    f.partition_reference = slice.producer.partition_reference;
                    f.partition_source_kind = slice.producer.partition_source_kind;
                    f.partition_evidence = slice.producer.partition_evidence;
                    f.tensor_shape = slice.producer.tensor_shape;
                    f.tensor_offset = slice.producer.tensor_offset;
                    f.tensor_extent = slice.producer.tensor_extent;
                    f.dependency_fragment_ids = {slice.producer.fragment_id};
                    auto &op = *v.collective_operation;
                    op.fragment_id = f.fragment_id;
                    op.collective_id = f.fragment_id + "::collective";
                    op.message_bytes = slice.bytes;
                    terminal.push_back(f.fragment_id);
                    need(out.size() < 100000, "TILELANG_MODEL_FRAGMENT_BUDGET");
                    out.push_back(std::move(v));
                }
                pending_outputs.erase(parent);
                continue;
            }
            auto v = base;
            v.fragment.dependency_fragment_ids = ready;
            terminal = {base.fragment.fragment_id};
            out.push_back(std::move(v));
            continue;
        }
        const auto &s = *selected;
        const auto g = parse_tilelang_kernel_program(s.program);
        const auto program_sha = Core::sha256_content(s.program);
        const auto costs = source_costs(p,s,g);
        need(base.device_task && base.device_task->kernel_family == "matmul" &&
                 base.fragment.modeling_granularity == "operator",
             "TILELANG_MODEL_NOT_GEMM");
        const auto &task = *base.device_task;
        need(task.scalar_flops == 0 && task.matrix_batch_count == 1,
             "TILELANG_MODEL_FUSED_OR_BATCH_UNSUPPORTED");
        need(task.matrix_m == g.M && task.matrix_n == g.N && task.matrix_k == g.K &&
                 task.flop_count == 2.L * g.M * g.N * g.K,
             "TILELANG_MODEL_SHAPE_OR_WORK_MISMATCH");
        const auto prefix = base.fragment.fragment_id + "/tilelang/" + s.id + "/";
        const auto operation_id = [&](const TileLangOp &o) { return prefix + o.id; };
        const auto semantic_id = [&](uint64_t task, const std::string &kind, uint64_t k = 0) {
            for (const auto &[id, o] : g.ops)
                if (o.task == task && o.kind == kind && o.k == k)
                    return prefix + id;
            throw std::runtime_error("TILELANG_MODEL_OPERATION_MISSING");
        };
        const auto ceildiv = [](uint64_t x, uint64_t y) { return x / y + (x % y != 0); };
        std::map<std::string, uint64_t> indegree = g.remaining;
        std::set<std::string> roots;
        std::vector<std::string> ordered;
        for (const auto &[id, count] : indegree)
            if (!count)
                roots.insert(id);
        while (!roots.empty()) {
            const auto id = *roots.begin();
            roots.erase(roots.begin());
            ordered.push_back(id);
            const auto followers = g.followers.find(id);
            if (followers != g.followers.end())
                for (const auto &child : followers->second)
                    if (--indegree.at(child) == 0)
                        roots.insert(child);
        }
        need(ordered.size() == g.ops.size(), "TILELANG_MODEL_SOURCE_CYCLE");
        for (const auto &id : ordered) {
            const auto &o = g.ops.at(id);
            const auto &worker = g.tasks.at(o.task);
            auto v = base;
            auto &f = v.fragment;
            auto &t = *v.device_task;
            f.fragment_id = operation_id(o);
            f.local_partition_id = base.fragment.local_partition_id + "/" + o.id;
            f.operation_kind = base.fragment.operation_kind + "/tilelang/" + o.kind;
            f.partition_reference =
                "tilelang:" + g.source_sha + ":" + program_sha;
            f.partition_source_kind = Execution::PartitionSourceKind::Generated;
            f.partition_evidence = {"synthetic_trace",
                                    g.source_sha,
                                    "strict_source_ast_declared_async_ring_v1",
                                    "uncalibrated",
                                    "synthetic_consistency",
                                    {},
                                    {"fragment_graph", "service_costs"}};
            f.modeling_granularity = "tile";
            f.dependency_fragment_ids.clear();
            for (const auto &dep : o.deps)
                f.dependency_fragment_ids.push_back(prefix + dep);
            if (o.deps.empty())
                f.dependency_fragment_ids = ready;
            f.tensor_shape = {g.M, g.N};
            f.tensor_offset = {worker.row * g.BM, worker.column * g.BN};
            f.tensor_extent = {g.BM, g.BN};
            f.data_request_id.clear();
            f.data_begin_token = f.data_end_token =
                0; // Batched tensor rows, never invent a request owner.
            t.task_id = f.fragment_id + "::device";
            t.fragment_id = f.fragment_id;
            t.operation_kind = f.operation_kind;
            t.kernel_key = f.partition_reference;
            t.kernel_family = "elementwise";
            t.matrix_m = g.BM;
            t.matrix_n = g.BN;
            t.matrix_k = g.BK;
            t.shape = {g.BM, g.BN};
            t.flop_count = t.scalar_flops = 0;
            t.memory_bytes = t.copy_bytes = 0;
            t.charge_launch_overhead = false;
            t.kind = S4::DeviceTaskKind::Control;
            t.declared_service_ps = g.control;
            if (o.kind == "copy_a") {
                t.kind = S4::DeviceTaskKind::Memory;
                t.memory_bytes = 2 * g.BM * g.BK;
            }
            if (o.kind == "copy_b") {
                t.kind = S4::DeviceTaskKind::Memory;
                t.memory_bytes = 2 * g.BK * g.BN;
            }
            if (o.kind == "store") {
                t.kind = S4::DeviceTaskKind::Memory;
                t.memory_bytes = 2 * g.BM * g.BN;
            }
            if (t.memory_bytes)
                t.declared_service_ps = ceildiv(t.memory_bytes, g.copy_rate);
            if (o.kind == "gemm") {
                t.kind = S4::DeviceTaskKind::Compute;
                t.flop_count = static_cast<double>(2 * g.BM * g.BN * g.BK);
                t.declared_service_ps =
                    ceildiv(static_cast<uint64_t>(t.flop_count), g.compute_rate);
            }
            if (o.kind == "epilogue") {
                t.kind = S4::DeviceTaskKind::Compute;
                t.declared_service_ps = g.epilogue;
            }
            t.source_program_sha256 = program_sha;
            t.source_kernel_sha256 = g.source_sha;
            t.source_operation_id = o.id;
            t.source_selection_id = s.id;
            t.source_operator_instance = base.fragment.operation_kind;
            t.source_operation_kind = o.kind;
            t.stream_id = f.fragment_id;
            t.reduction_begin = o.k * g.BK;
            t.reduction_end = (o.k + 1) * g.BK;
            if(costs)apply_cost(t,*costs,o);
            if (o.kind == "acquire")
                v.buffer_outputs = {{pool(s, worker.worker, "slot" + std::to_string(o.slot)),
                                     2 * (g.BM * g.BK + g.BK * g.BN),
                                     {semantic_id(o.task, "release", o.k)}}};
            if (o.kind == "clear")
                v.buffer_outputs = {{pool(s, worker.worker, "acc"),
                                     g.BM * g.BN * 4,
                                     {semantic_id(o.task, "task_done")}}};
            if (o.kind == "store" && s.output_policy == "tile_ready_allreduce")
                pending_outputs[base.fragment.fragment_id].push_back({f, 2 * g.BM * g.BN});
            if (o.kind == "task_done")
                terminal.push_back(f.fragment_id);
            need(out.size() < 100000, "TILELANG_MODEL_FRAGMENT_BUDGET");
            out.push_back(std::move(v));
        }
        need(!terminal.empty(), "TILELANG_MODEL_COMPLETION_MISSING");
    }
    need(pending_outputs.empty(), "TILELANG_OUTPUT_COLLECTIVE_CONSUMER_MISSING");
    for (auto &v : out)
        v.expected_fragment_count_for_call = out.size();
    return out;
}
} // namespace TileSim::Core
