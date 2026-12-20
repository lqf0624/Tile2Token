#include "Core/CalibrationProfileJson.h"
#include "Core/TextSupport.h"
#include <cmath>
#include <iomanip>
#include <sstream>
#include <stdexcept>
#include <set>
#include <initializer_list>
namespace TileSim::Core {
namespace {
void require_known_fields(const JsonObject& object,
                          std::initializer_list<const char*> fields,
                          const char* scope) {
    std::set<std::string> allowed;
    for (const auto* field : fields) allowed.insert(field);
    for (const auto& item : object)
        if (allowed.count(item.first) == 0)
            throw std::runtime_error(std::string("DEVICE_PROFILE_UNKNOWN_FIELD: ") + scope + "." + item.first);
}
}
std::string profile_json(const JsonValue& v) {
    if(v.is_string()) return "\""+escape_json_string(v.as_string())+"\"";
    if(v.is_bool()) return v.as_bool()?"true":"false";
    if(v.is_number()) { std::ostringstream s; s<<std::setprecision(17)<<v.as_number(); return s.str(); }
    if(v.is_null()) return "null";
    std::string s=v.is_array()?"[":"{"; bool first=true;
    if(v.is_array()) for(const auto& x:v.as_array()) { if(!first)s+=",";first=false;s+=profile_json(x); }
    else for(const auto& [k,x]:v.as_object()) { if(!first)s+=",";first=false;s+="\""+escape_json_string(k)+"\":"+profile_json(x); }
    return s+(v.is_array()?"]":"}");
}
DeviceProfileCondition parse_device_profile_condition(const JsonObject& o) {
    require_known_fields(o, {"gpu_model", "device_id", "driver_version", "cuda_version",
        "runtime_version", "compiler_version", "model_id", "model_version", "engine_version",
        "dtype", "calibration_basis", "operator_family", "stage", "execution_signature", "m", "n", "k",
        "sequence_length", "heads", "hidden_size", "batch", "concurrency", "tp", "ep",
        "competing", "concurrent_streams"}, "condition");
    DeviceProfileCondition p;
#define TEXT(k) p.k=get_string(o,#k);
    TEXT(gpu_model) TEXT(device_id) TEXT(driver_version) TEXT(cuda_version) TEXT(runtime_version)
    TEXT(compiler_version) TEXT(model_id) TEXT(model_version) TEXT(engine_version) TEXT(dtype)
    TEXT(calibration_basis) TEXT(operator_family) TEXT(stage) TEXT(execution_signature)
#undef TEXT
#define UINT(k) { double v=get_number(o,#k); if(!std::isfinite(v)||v<0||v>9007199254740991.||std::floor(v)!=v) throw std::runtime_error("DEVICE_PROFILE_INTEGER_INVALID: " #k);p.k=static_cast<uint64_t>(v); }
    UINT(m) UINT(n) UINT(k) UINT(sequence_length) UINT(heads) UINT(hidden_size) UINT(batch)
    UINT(concurrency) UINT(tp) UINT(ep)
#undef UINT
    p.competing=get_bool(o,"competing");p.concurrent_streams=get_bool(o,"concurrent_streams");return p;
}
DevicePerformanceProfile parse_device_performance_profile(const JsonObject& o) {
    require_known_fields(o, {"schema_version", "profile_id", "gpu_model", "device_id",
        "driver_version", "cuda_version", "runtime_version", "compiler_version", "model_id",
        "model_version", "engine_version", "dtype", "calibration_basis", "operator_families",
        "stages", "portable_peak_tflops", "portable_memory_bandwidth_gbps",
        "portable_copy_bandwidth_gbps", "portable_launch_overhead_ps", "evidence", "points"}, "profile");
    DevicePerformanceProfile p;
#define TEXT(k) p.k=get_string(o,#k);
    TEXT(schema_version) TEXT(profile_id) TEXT(gpu_model) TEXT(device_id) TEXT(driver_version)
    TEXT(cuda_version) TEXT(runtime_version) TEXT(compiler_version) TEXT(model_id) TEXT(model_version)
    TEXT(engine_version) TEXT(dtype) TEXT(calibration_basis)
#undef TEXT
    p.operator_families=get_string_array(o,"operator_families");p.stages=get_string_array(o,"stages");
#define NUM(k) p.k=get_number(o,#k);
    NUM(portable_peak_tflops) NUM(portable_memory_bandwidth_gbps) NUM(portable_copy_bandwidth_gbps) NUM(portable_launch_overhead_ps)
#undef NUM
    const auto& e=o.at("evidence").as_object();p.evidence.asset_id=get_string(e,"asset_id");p.evidence.asset_sha256=get_string(e,"asset_sha256");
    const auto& v=e.at("provenance").as_object();auto& q=p.evidence.provenance;
    const auto mode=get_string(v,"source_mode");
    if(mode=="synthetic_trace")q.source_mode=TraceSourceMode::SyntheticTrace;
    else if(mode=="real_trace")q.source_mode=TraceSourceMode::RealTrace;
    else if(mode=="compatibility_harness_trace")q.source_mode=TraceSourceMode::CompatibilityHarnessTrace;
    else throw std::runtime_error("DEVICE_PROFILE_SOURCE_MODE_INVALID");
    const auto level=get_string(v,"calibration_level");
    q.calibration_level=calibration_level_from_string(level);
    if(q.calibration_level==CalibrationLevel::Unknown)
        throw std::runtime_error("DEVICE_PROFILE_CALIBRATION_LEVEL_INVALID");
    const auto scope=get_string(v,"allowed_claim_scope");
    q.allowed_claim_scope=allowed_claim_scope_from_string(scope);
    if(q.allowed_claim_scope==AllowedClaimScope::Unknown)
        throw std::runtime_error("DEVICE_PROFILE_CLAIM_SCOPE_INVALID");
    q.source_id=get_string(v,"source_id");q.generation_path=get_string(v,"generation_path");
    for(const auto& value:o.at("points").as_array()) {
        const auto& x=value.as_object();
        require_known_fields(x, {"point_id", "condition", "launch_overhead_ps", "compute_service_ps",
            "memory_service_ps", "overlap_efficiency", "service_scale", "unit", "shape_min", "shape_max"}, "point");
        DevicePerformancePoint t;t.point_id=get_string(x,"point_id");
        t.condition=parse_device_profile_condition(x.at("condition").as_object());
        t.launch_overhead_ps=get_number(x,"launch_overhead_ps");t.compute_service_ps=get_number(x,"compute_service_ps");
        t.memory_service_ps=get_number(x,"memory_service_ps");t.overlap_efficiency=get_number(x,"overlap_efficiency");
        t.service_scale=get_number(x,"service_scale",1);t.unit=get_string(x,"unit","ps");
        const auto bounds=parse_device_profile_condition({{"m",x.count("shape_min")?x.at("shape_min"):JsonValue{0.}}, {"n",x.count("shape_max")?x.at("shape_max"):JsonValue{0.}}});
        t.shape_min=bounds.m;t.shape_max=bounds.n;p.points.push_back(t);
    }
    const auto result = validate_device_performance_profile(p);
    if (!result.succeeded()) {
        const auto &error = result.errors.front();
        throw std::runtime_error("DEVICE_PERFORMANCE_PROFILE_INVALID: " + error.code + " at " + error.field_path);
    }
    return p;
}
}
