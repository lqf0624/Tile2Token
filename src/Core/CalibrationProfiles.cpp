#include "Core/CalibrationProfiles.h"

#include "Core/TextSupport.h"
#include "S4_Device/DeviceResourceStateMachine.h"
#include "S6_Fabric/ModularFabric.h"
#include "S8_Validation/CalibrationEvidence.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <initializer_list>
#include <iomanip>
#include <limits>
#include <set>
#include <sstream>
#include <utility>

namespace TileSim::Core {
namespace {

bool finite_non_negative(const double value) {
    return std::isfinite(value) && value >= 0.0;
}

bool finite_positive(const double value) {
    return std::isfinite(value) && value > 0.0;
}

bool finite_sim_time_ps(const double value) {
    if (!finite_non_negative(value))
        return false;
    // A double conversion of uint64_t::max() rounds to 2^64.  The greatest
    // representable double strictly below that value is the safe upper bound
    // for a subsequent ceil()->uint64_t conversion.
    const double max_representable =
        std::nextafter(static_cast<double>(std::numeric_limits<uint64_t>::max()), 0.0);
    return value <= max_representable;
}

std::string lower_copy(const std::string &value) {
    std::string result = value;
    std::transform(result.begin(), result.end(), result.begin(),
                   [](const unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return result;
}

bool sha256(const std::string &value) {
    if (value.size() != 64) {
        return false;
    }
    return std::all_of(value.begin(), value.end(),
                       [](const unsigned char ch) { return std::isxdigit(ch) != 0; });
}

ContractResult invalid(const std::string &code, const std::string &message,
                       const std::string &field) {
    return contract_fail_closed(ErrorCategory::InvalidInput, code, message, field);
}

ContractResult conflict(const std::string &code, const std::string &message,
                        const std::string &field) {
    return contract_fail_closed(ErrorCategory::ContractViolation, code, message, field);
}

ContractResult validate_evidence(const ProfileEvidenceBinding &binding,
                                 const std::string &field_prefix) {
    if (binding.asset_id.empty() || !sha256(binding.asset_sha256)) {
        return invalid("PROFILE_EVIDENCE_IDENTITY_INVALID",
                       "profile evidence requires an asset id and a 64-character SHA-256",
                       field_prefix);
    }
    if (binding.provenance.source_mode == TraceSourceMode::Unknown ||
        binding.provenance.calibration_level == CalibrationLevel::Unknown ||
        binding.provenance.allowed_claim_scope == AllowedClaimScope::Unknown ||
        binding.provenance.source_id.empty() || binding.provenance.generation_path.empty()) {
        return invalid("PROFILE_EVIDENCE_PROVENANCE_MISSING",
                       "profile evidence must declare source, calibration, claim, source id, and "
                       "generation path",
                       field_prefix + ".provenance");
    }
    if (binding.provenance.source_mode != TraceSourceMode::RealTrace &&
        (binding.provenance.calibration_level == CalibrationLevel::Calibrated ||
         binding.provenance.calibration_level == CalibrationLevel::HeldOutValidated ||
         binding.provenance.allowed_claim_scope == AllowedClaimScope::CalibratedPrediction ||
         binding.provenance.allowed_claim_scope == AllowedClaimScope::HeldOutValidation)) {
        return conflict("PROFILE_EVIDENCE_CLAIM_UPGRADE",
                        "synthetic or compatibility evidence cannot claim real calibration",
                        field_prefix + ".provenance");
    }
    return contract_success();
}

bool same_or_declared(const std::string &declared, const std::string &requested) {
    return !declared.empty() && !requested.empty() && declared == requested;
}

bool device_identity_matches(const DevicePerformanceProfile &profile,
                             const DeviceProfileCondition &input) {
    return same_or_declared(profile.gpu_model, input.gpu_model) &&
           same_or_declared(profile.device_id, input.device_id) &&
           same_or_declared(profile.driver_version, input.driver_version) &&
           same_or_declared(profile.cuda_version, input.cuda_version) &&
           same_or_declared(profile.runtime_version, input.runtime_version) &&
           same_or_declared(profile.compiler_version, input.compiler_version) &&
           same_or_declared(profile.model_id, input.model_id) &&
           same_or_declared(profile.model_version, input.model_version) &&
           same_or_declared(profile.engine_version, input.engine_version) &&
           same_or_declared(profile.dtype, input.dtype) &&
           same_or_declared(profile.calibration_basis, input.calibration_basis);
}

bool device_point_categories_match(const DevicePerformancePoint &point,
                                   const DeviceProfileCondition &input) {
    const auto &condition = point.condition;
    if (input.operator_family.empty() || input.stage.empty())
        return false;
    return condition.operator_family == input.operator_family && condition.stage == input.stage &&
           condition.competing == input.competing &&
           condition.concurrent_streams == input.concurrent_streams &&
           (condition.batch == 0 || condition.batch == input.batch) &&
           (condition.concurrency == 0 || condition.concurrency == input.concurrency) &&
           (condition.tp == 0 || condition.tp == input.tp) &&
           (condition.ep == 0 || condition.ep == input.ep);
}

bool device_point_identity_matches_profile(const DevicePerformanceProfile &profile,
                                           const DeviceProfileCondition &condition) {
    const auto matches_if_set = [](const std::string &declared, const std::string &profile_value) {
        return declared.empty() || declared == profile_value;
    };
    return matches_if_set(condition.gpu_model, profile.gpu_model) &&
           matches_if_set(condition.device_id, profile.device_id) &&
           matches_if_set(condition.driver_version, profile.driver_version) &&
           matches_if_set(condition.cuda_version, profile.cuda_version) &&
           matches_if_set(condition.runtime_version, profile.runtime_version) &&
           matches_if_set(condition.compiler_version, profile.compiler_version) &&
           matches_if_set(condition.model_id, profile.model_id) &&
           matches_if_set(condition.model_version, profile.model_version) &&
           matches_if_set(condition.engine_version, profile.engine_version) &&
           matches_if_set(condition.dtype, profile.dtype) &&
           matches_if_set(condition.calibration_basis, profile.calibration_basis);
}

uint64_t shape_value(const DeviceProfileCondition &condition) {
    if (condition.m != 0)
        return condition.m;
    if (condition.sequence_length != 0)
        return condition.sequence_length;
    if (condition.n != 0)
        return condition.n;
    if (condition.hidden_size != 0)
        return condition.hidden_size;
    return 0;
}

struct ShapeDimension {
    const char *name;
    uint64_t DeviceProfileCondition::*member;
};

const std::array<ShapeDimension, 6> &shape_dimensions() {
    static const std::array<ShapeDimension, 6> dimensions = {{
        {"m", &DeviceProfileCondition::m},
        {"n", &DeviceProfileCondition::n},
        {"k", &DeviceProfileCondition::k},
        {"sequence_length", &DeviceProfileCondition::sequence_length},
        {"heads", &DeviceProfileCondition::heads},
        {"hidden_size", &DeviceProfileCondition::hidden_size},
    }};
    return dimensions;
}

bool device_point_shape_covers(const DevicePerformancePoint &point,
                               const DeviceProfileCondition &input) {
    const auto target = shape_value(input);
    if (target == 0)
        return false;
    const auto declared_shape = shape_value(point.condition);
    const auto low = point.shape_min == 0 ? declared_shape : point.shape_min;
    const auto high = point.shape_max == 0 ? declared_shape : point.shape_max;
    return low != 0 && high >= low && target >= low && target <= high;
}

bool same_shape(const DeviceProfileCondition &lhs, const DeviceProfileCondition &rhs) {
    return (lhs.m == 0 || rhs.m == 0 || lhs.m == rhs.m) &&
           (lhs.n == 0 || rhs.n == 0 || lhs.n == rhs.n) &&
           (lhs.k == 0 || rhs.k == 0 || lhs.k == rhs.k) &&
           (lhs.sequence_length == 0 || rhs.sequence_length == 0 ||
            lhs.sequence_length == rhs.sequence_length) &&
           (lhs.heads == 0 || rhs.heads == 0 || lhs.heads == rhs.heads) &&
           (lhs.hidden_size == 0 || rhs.hidden_size == 0 || lhs.hidden_size == rhs.hidden_size);
}

bool shape_compatible_except(const DeviceProfileCondition &lhs, const DeviceProfileCondition &rhs,
                             const DeviceProfileCondition &input,
                             const uint64_t DeviceProfileCondition::*varying_dimension) {
    for (const auto &dimension : shape_dimensions()) {
        if (dimension.member == varying_dimension)
            continue;
        const auto lhs_value = lhs.*(dimension.member);
        const auto rhs_value = rhs.*(dimension.member);
        const auto input_value = input.*(dimension.member);
        if (input_value == 0) {
            // An omitted coordinate cannot silently authorize interpolation
            // between endpoints that move along another shape axis.
            if (lhs_value != rhs_value)
                return false;
        } else if ((lhs_value != 0 && lhs_value != input_value) ||
                   (rhs_value != 0 && rhs_value != input_value)) {
            return false;
        }
    }
    return true;
}

DevicePerformancePoint interpolate_device(const DevicePerformancePoint &low,
                                          const DevicePerformancePoint &high,
                                          const DeviceProfileCondition &input,
                                          const uint64_t DeviceProfileCondition::*dimension) {
    DevicePerformancePoint result = low;
    const auto low_shape = low.condition.*dimension;
    const auto high_shape = high.condition.*dimension;
    const auto target_shape = input.*dimension;
    const double weight = high_shape == low_shape ? 0.0
                                                  : static_cast<double>(target_shape - low_shape) /
                                                        static_cast<double>(high_shape - low_shape);
    const auto lerp = [weight](const double lhs, const double rhs) {
        return lhs + (rhs - lhs) * weight;
    };
    result.point_id = low.point_id + ".." + high.point_id;
    result.condition = input;
    result.launch_overhead_ps = lerp(low.launch_overhead_ps, high.launch_overhead_ps);
    result.compute_service_ps = lerp(low.compute_service_ps, high.compute_service_ps);
    result.memory_service_ps = lerp(low.memory_service_ps, high.memory_service_ps);
    result.overlap_efficiency = lerp(low.overlap_efficiency, high.overlap_efficiency);
    result.shape_min = std::min(low.shape_min, high.shape_min);
    result.shape_max = std::max(low.shape_max, high.shape_max);
    result.service_scale = lerp(low.service_scale, high.service_scale);
    return result;
}

bool network_identity_matches(const NetworkResourceProfile &profile,
                              const NetworkProfileCondition &input) {
    return profile.domain_kind == input.domain_kind && profile.domain_id == input.domain_id &&
           profile.gpu_model == input.gpu_model && profile.node_topology == input.node_topology &&
           profile.topology_id == input.topology_id && profile.link_id == input.link_id &&
           profile.calibration_basis == input.calibration_basis;
}

bool network_point_categories_match(const NetworkTimingPoint &point,
                                    const NetworkProfileCondition &input) {
    const auto &declared = point.condition;
    return lower_copy(declared.collective_type) == lower_copy(input.collective_type) &&
           declared.algorithm == input.algorithm &&
           declared.concurrent_streams == input.concurrent_streams &&
           declared.concurrent_flow_count == input.concurrent_flow_count &&
           declared.collective_rounds == input.collective_rounds &&
           declared.kv_handoff == input.kv_handoff;
}

bool network_point_ranges_overlap(const NetworkTimingPoint &lhs, const NetworkTimingPoint &rhs) {
    if (!network_point_categories_match(lhs, rhs.condition) ||
        lhs.message_min_bytes == lhs.message_max_bytes ||
        rhs.message_min_bytes == rhs.message_max_bytes) {
        return false;
    }
    return std::max(lhs.message_min_bytes, rhs.message_min_bytes) <=
           std::min(lhs.message_max_bytes, rhs.message_max_bytes);
}

NetworkTimingPoint interpolate_network(const NetworkTimingPoint &low,
                                       const NetworkTimingPoint &high,
                                       const NetworkProfileCondition &input) {
    NetworkTimingPoint result = low;
    const auto low_size =
        low.condition.message_bytes != 0 ? low.condition.message_bytes : low.message_min_bytes;
    const auto high_size =
        high.condition.message_bytes != 0 ? high.condition.message_bytes : high.message_min_bytes;
    const double weight = high_size == low_size
                              ? 0.0
                              : static_cast<double>(input.message_bytes - low_size) /
                                    static_cast<double>(high_size - low_size);
    const auto lerp = [weight](const double lhs, const double rhs) {
        return lhs + (rhs - lhs) * weight;
    };
    result.point_id = low.point_id + ".." + high.point_id;
    result.condition = input;
    result.message_min_bytes = std::min(low.message_min_bytes, high.message_min_bytes);
    result.message_max_bytes = std::max(low.message_max_bytes, high.message_max_bytes);
    result.serialization_ps = lerp(low.serialization_ps, high.serialization_ps);
    result.queueing_ps = lerp(low.queueing_ps, high.queueing_ps);
    result.propagation_ps = lerp(low.propagation_ps, high.propagation_ps);
    result.service_ps = lerp(low.service_ps, high.service_ps);
    result.completion_ps = lerp(low.completion_ps, high.completion_ps);
    result.backpressure_ps = lerp(low.backpressure_ps, high.backpressure_ps);
    result.effective_bandwidth_gbps =
        lerp(low.effective_bandwidth_gbps, high.effective_bandwidth_gbps);
    return result;
}

std::string number(const double value) {
    std::ostringstream out;
    out << std::setprecision(17) << value;
    return out.str();
}

} // namespace

std::string to_string(const ProfileSelectionKind kind) {
    switch (kind) {
    case ProfileSelectionKind::Exact:
        return "exact";
    case ProfileSelectionKind::Interpolated:
        return "interpolated";
    case ProfileSelectionKind::PortableFallback:
        return "portable_fallback";
    }
    return "portable_fallback";
}

ContractResult validate_device_performance_profile(const DevicePerformanceProfile &profile) {
    if (profile.schema_version != kDevicePerformanceProfileSchemaVersion) {
        return invalid("DEVICE_PROFILE_SCHEMA_UNSUPPORTED", "unsupported device profile schema",
                       "schema_version");
    }
    if (profile.profile_id.empty() || profile.gpu_model.empty() || profile.device_id.empty() ||
        profile.driver_version.empty() || profile.cuda_version.empty() ||
        profile.runtime_version.empty() || profile.compiler_version.empty() ||
        profile.model_id.empty() || profile.model_version.empty() ||
        profile.engine_version.empty() || profile.dtype.empty() ||
        profile.calibration_basis.empty()) {
        return invalid(
            "DEVICE_PROFILE_FIELD_MISSING",
            "device profile requires hardware, software, model, dtype, and calibration basis",
            "profile");
    }
    if (!finite_positive(profile.portable_peak_tflops) ||
        !finite_positive(profile.portable_memory_bandwidth_gbps) ||
        !finite_positive(profile.portable_copy_bandwidth_gbps) ||
        !finite_sim_time_ps(profile.portable_launch_overhead_ps)) {
        return invalid("DEVICE_PROFILE_COST_INVALID",
                       "portable device costs must be finite and positive where required",
                       "portable_cost");
    }
    auto evidence = validate_evidence(profile.evidence, "evidence");
    if (!evidence.succeeded())
        return evidence;
    if (profile.points.empty()) {
        return invalid("DEVICE_PROFILE_POINTS_MISSING", "device profile has no measured points",
                       "points");
    }
    std::set<std::string> point_ids;
    for (size_t index = 0; index < profile.points.size(); ++index) {
        const auto &point = profile.points[index];
        if (point.point_id.empty() || !point_ids.insert(point.point_id).second) {
            return conflict("DEVICE_PROFILE_POINT_DUPLICATE", "device point ids must be unique",
                            "points[" + std::to_string(index) + "].point_id");
        }
        if ((!point.condition.execution_signature.empty() &&
             (point.condition.execution_signature.size() > 262144 ||
              (point.condition.execution_signature.find("tilesim.attention_workload.v1|") != 0 &&
               !(point.condition.execution_signature.find("tilesim.fused_moe_workload.v1|") == 0 &&
                 point.condition.execution_signature.size() == std::string("tilesim.fused_moe_workload.v1|").size() + 64 &&
                 std::all_of(point.condition.execution_signature.end()-64, point.condition.execution_signature.end(),
                             [](char c){return (c>='0'&&c<='9') || (c>='a'&&c<='f');}))))) ||
            point.condition.operator_family.empty() || point.condition.stage.empty() ||
            !device_point_identity_matches_profile(profile, point.condition) ||
            (point.condition.stage != "prefill" && point.condition.stage != "decode" &&
             point.condition.stage != "mixed") ||
            (!profile.operator_families.empty() &&
             std::find(profile.operator_families.begin(), profile.operator_families.end(),
                       point.condition.operator_family) == profile.operator_families.end()) ||
            (!profile.stages.empty() && std::find(profile.stages.begin(), profile.stages.end(),
                                                  point.condition.stage) == profile.stages.end()) ||
            point.unit != "ps" || point.shape_min > point.shape_max ||
            !finite_sim_time_ps(point.launch_overhead_ps) ||
            !finite_sim_time_ps(point.compute_service_ps) ||
            !finite_sim_time_ps(point.memory_service_ps) ||
            (point.compute_service_ps == 0 && point.memory_service_ps == 0) ||
            !finite_non_negative(point.overlap_efficiency) || point.overlap_efficiency > 1.0 ||
            !finite_positive(point.service_scale)) {
            return invalid("DEVICE_PROFILE_POINT_INVALID",
                           "device point has invalid stage, unit, shape, or cost",
                           "points[" + std::to_string(index) + "]");
        }
    }
    return contract_success();
}

ContractResult validate_device_profile_ids(const std::vector<DevicePerformanceProfile> &profiles) {
    std::set<std::string> ids;
    for (size_t index = 0; index < profiles.size(); ++index) {
        auto valid = validate_device_performance_profile(profiles[index]);
        if (!valid.succeeded())
            return valid;
        if (!ids.insert(profiles[index].profile_id).second) {
            return conflict("DEVICE_PROFILE_ID_DUPLICATE", "device profile ids must be unique",
                            "profiles[" + std::to_string(index) + "].profile_id");
        }
    }
    return contract_success();
}

std::string attention_profile_execution_signature(
    const std::string &kernel_variant, std::vector<std::array<uint64_t, 3>> windows) {
    if (kernel_variant.empty() || kernel_variant.size() > 4096 || windows.empty() || windows.size() > 4096)
        throw std::invalid_argument("ATTENTION_PROFILE_SIGNATURE_INPUT_INVALID");
    std::sort(windows.begin(), windows.end());
    std::ostringstream out;
    out << "tilesim.attention_workload.v1|" << kernel_variant.size() << ':' << kernel_variant;
    for (const auto &w : windows) {
        if (w[1] <= w[0] || w[2] < w[1])
            throw std::invalid_argument("ATTENTION_PROFILE_SIGNATURE_WINDOW_INVALID");
        out << '|' << w[0] << ',' << w[1] << ',' << w[2];
    }
    return out.str();
}

static DeviceProfileSelection select_device_profile_impl(const DevicePerformanceProfile &profile,
                                                         const DeviceProfileCondition &input,
                                                         const bool allow_portable_fallback, const ContractResult &valid) {
    DeviceProfileSelection selection;
    selection.profile_id = profile.profile_id;
    selection.calibration_basis = profile.calibration_basis;
    selection.input = input;
    selection.evidence = profile.evidence;
    selection.portable_peak_tflops = profile.portable_peak_tflops;
    selection.portable_memory_bandwidth_gbps = profile.portable_memory_bandwidth_gbps;
    selection.portable_copy_bandwidth_gbps = profile.portable_copy_bandwidth_gbps;
    selection.portable_launch_overhead_ps = profile.portable_launch_overhead_ps;
    if (!valid.succeeded()) {
        selection.result = valid;
        selection.reason = "profile_invalid";
        return selection;
    }
    if (!device_identity_matches(profile, input)) {
        selection.result = invalid("DEVICE_PROFILE_CONDITION_MISMATCH",
                                   "GPU, software, model, engine, or dtype does not match profile",
                                   "condition.identity");
        selection.reason = "identity_mismatch_fail_closed";
        return selection;
    }
    std::vector<const DevicePerformancePoint *> candidates;
    for (const auto &point : profile.points) {
        if (device_point_categories_match(point, input))
            candidates.push_back(&point);
    }
    if (candidates.empty()) {
        selection.result = invalid("DEVICE_PROFILE_OPERATOR_STAGE_MISMATCH",
                                   "operator family, stage, or execution condition is not covered",
                                   "condition.operator_family");
        selection.reason = "operator_or_stage_mismatch_fail_closed";
        return selection;
    }
    // A signature scopes workload composition and implementation, independently
    // of numeric shape interpolation. Legacy empty signatures are not evidence
    // for a workload that now declares a precise Attention scope.
    candidates.erase(std::remove_if(candidates.begin(), candidates.end(), [&](const auto *point) {
        return point->condition.execution_signature != input.execution_signature;
    }), candidates.end());
    if (candidates.empty()) {
        if (allow_portable_fallback) {
            selection.kind = ProfileSelectionKind::PortableFallback;
            selection.service_scale = 1.0;
            selection.result = contract_success();
            selection.reason = "execution_signature_out_of_scope_portable_analytical_fallback";
        } else {
            selection.result = invalid("DEVICE_PROFILE_EXECUTION_SCOPE_UNSUPPORTED",
                "execution workload or kernel variant is outside the measured scope", "condition.execution_signature");
            selection.reason = "execution_signature_mismatch_fail_closed";
        }
        return selection;
    }
    for (const auto *candidate : candidates) {
        if (same_shape(candidate->condition, input) &&
            device_point_shape_covers(*candidate, input)) {
            selection.kind = ProfileSelectionKind::Exact;
            selection.point = *candidate;
            selection.service_scale = candidate->service_scale;
            selection.result = contract_success();
            selection.reason = "exact_shape_and_condition";
            return selection;
        }
    }
    for (const auto &dimension : shape_dimensions()) {
        const auto target = input.*(dimension.member);
        if (target == 0)
            continue;
        std::vector<const DevicePerformancePoint *> ordered;
        for (const auto *candidate : candidates) {
            if (candidate->condition.*(dimension.member) != 0)
                ordered.push_back(candidate);
        }
        std::sort(ordered.begin(), ordered.end(), [&](const auto *lhs, const auto *rhs) {
            return lhs->condition.*(dimension.member) < rhs->condition.*(dimension.member);
        });
        for (size_t index = 1; index < ordered.size(); ++index) {
            const auto *low = ordered[index - 1];
            const auto *high = ordered[index];
            const auto low_shape = low->condition.*(dimension.member);
            const auto high_shape = high->condition.*(dimension.member);
            if (low_shape < target && target < high_shape &&
                shape_compatible_except(low->condition, high->condition, input, dimension.member)) {
                selection.kind = ProfileSelectionKind::Interpolated;
                selection.point = interpolate_device(*low, *high, input, dimension.member);
                selection.service_scale = selection.point.service_scale;
                selection.result = contract_success();
                selection.reason =
                    std::string("bounded_") + dimension.name + "_shape_interpolation";
                return selection;
            }
        }
    }
    if (allow_portable_fallback) {
        selection.kind = ProfileSelectionKind::PortableFallback;
        selection.service_scale = 1.0;
        selection.result = contract_success();
        selection.reason = "shape_out_of_range_portable_analytical_fallback";
        return selection;
    }
    selection.result =
        invalid("DEVICE_PROFILE_RANGE_UNSUPPORTED",
                "device condition is outside the declared profile range", "condition.shape");
    selection.reason = "range_out_of_range_fail_closed";
    return selection;
}

DeviceProfileSelection select_device_performance_profile(const DevicePerformanceProfile &profile,
                                                         const DeviceProfileCondition &input,
                                                         bool allow_portable_fallback) {
    return select_device_profile_impl(profile, input, allow_portable_fallback,
                                     validate_device_performance_profile(profile));
}

PreparedDevicePerformanceProfile::PreparedDevicePerformanceProfile(DevicePerformanceProfile profile)
    : profile_(std::move(profile)), validation_(validate_device_performance_profile(profile_)) {}

DeviceProfileSelection PreparedDevicePerformanceProfile::select(const DeviceProfileCondition &input,
                                                               bool allow_portable_fallback) const {
    return select_device_profile_impl(profile_, input, allow_portable_fallback, validation_);
}

ContractResult apply_device_performance_profile(const DeviceProfileSelection &selection,
                                                S4::DeviceResourceProfile &target) {
    if (!selection.result.succeeded())
        return selection.result;
    if (selection.profile_id.empty() || !finite_positive(selection.service_scale)) {
        return invalid("DEVICE_PROFILE_SELECTION_INVALID",
                       "cannot apply an invalid device selection", "selection");
    }
    target.profile_id = selection.profile_id;
    if (selection.kind == ProfileSelectionKind::PortableFallback) {
        target.peak_tflops = selection.portable_peak_tflops;
        target.memory_bandwidth_gbps = selection.portable_memory_bandwidth_gbps;
        target.copy_bandwidth_gbps = selection.portable_copy_bandwidth_gbps;
        if (!finite_sim_time_ps(selection.portable_launch_overhead_ps)) {
            return invalid("DEVICE_PROFILE_LAUNCH_OVERHEAD_OVERFLOW",
                           "portable launch overhead does not fit simulation time",
                           "selection.portable_launch_overhead_ps");
        }
        target.launch_overhead_ps =
            static_cast<uint64_t>(std::ceil(selection.portable_launch_overhead_ps));
    }
    target.peak_tflops = std::max(1e-9, target.peak_tflops);
    target.memory_bandwidth_gbps = std::max(1e-9, target.memory_bandwidth_gbps);
    target.copy_bandwidth_gbps = std::max(1e-9, target.copy_bandwidth_gbps);
    if (selection.kind != ProfileSelectionKind::PortableFallback) {
        if (!finite_sim_time_ps(selection.point.launch_overhead_ps)) {
            return invalid("DEVICE_PROFILE_LAUNCH_OVERHEAD_OVERFLOW",
                           "point launch overhead does not fit simulation time",
                           "selection.point.launch_overhead_ps");
        }
        target.launch_overhead_ps =
            static_cast<uint64_t>(std::ceil(selection.point.launch_overhead_ps));
    }
    if (selection.kind != ProfileSelectionKind::PortableFallback)
        target.overlap_efficiency = selection.point.overlap_efficiency;
    target.service_scale = selection.service_scale;
    target.profile_selection = to_string(selection.kind);
    target.profile_claim_scope = selection.kind == ProfileSelectionKind::PortableFallback
                                     ? S8::kClaimExploratory
                                     : to_string(selection.evidence.provenance.allowed_claim_scope);
    if (selection.kind != ProfileSelectionKind::PortableFallback &&
        selection.evidence.provenance.source_mode == TraceSourceMode::RealTrace &&
        (selection.evidence.provenance.allowed_claim_scope ==
             AllowedClaimScope::CalibratedPrediction ||
         selection.evidence.provenance.allowed_claim_scope ==
             AllowedClaimScope::HeldOutValidation)) {
        target.profile_claim_scope = S8::kClaimAwaitingCalibration;
    }
    target.calibration_basis = selection.calibration_basis;
    target.calibration_asset_id = selection.evidence.asset_id;
    target.calibration_asset_sha256 = selection.evidence.asset_sha256;
    target.profile_source_id = selection.evidence.provenance.source_id;
    target.profile_generation_path = selection.evidence.provenance.generation_path;
    target.provenance = selection.evidence.provenance;
    if (selection.kind == ProfileSelectionKind::PortableFallback)
        target.provenance.allowed_claim_scope = AllowedClaimScope::Exploratory;
    return contract_success();
}

ContractResult validate_network_resource_profile(const NetworkResourceProfile &profile) {
    if (profile.schema_version != kNetworkResourceProfileSchemaVersion) {
        return invalid("NETWORK_PROFILE_SCHEMA_UNSUPPORTED", "unsupported network profile schema",
                       "schema_version");
    }
    if (profile.profile_id.empty() || profile.domain_id.empty() || profile.domain_kind.empty() ||
        (profile.domain_kind != "scale_up" && profile.domain_kind != "scale_out") ||
        profile.gpu_model.empty() || profile.node_topology.empty() || profile.topology_id.empty() ||
        profile.link_id.empty() || profile.calibration_basis.empty()) {
        return invalid(
            "NETWORK_PROFILE_FIELD_MISSING",
            "network profile requires domain, GPU, topology, link, and calibration basis",
            "profile");
    }
    auto evidence = validate_evidence(profile.evidence, "evidence");
    if (!evidence.succeeded())
        return evidence;
    if (profile.points.empty()) {
        return invalid("NETWORK_PROFILE_POINTS_MISSING", "network profile has no timing points",
                       "points");
    }
    std::set<std::string> point_ids;
    for (size_t index = 0; index < profile.points.size(); ++index) {
        const auto &point = profile.points[index];
        if (point.point_id.empty() || !point_ids.insert(point.point_id).second ||
            point.unit != "ps" ||
            (point.timing_scope != "unspecified" && point.timing_scope != "single_hop_transfer" &&
             point.timing_scope != "collective_operation") ||
            point.message_min_bytes > point.message_max_bytes ||
            point.message_max_bytes == 0 ||
            (point.message_min_bytes == point.message_max_bytes &&
             point.condition.message_bytes != point.message_min_bytes) ||
            (point.message_min_bytes < point.message_max_bytes &&
             (point.condition.message_bytes == 0 ||
              point.condition.message_bytes < point.message_min_bytes ||
              point.condition.message_bytes > point.message_max_bytes)) ||
            !finite_non_negative(point.serialization_ps) ||
            !finite_non_negative(point.queueing_ps) || !finite_non_negative(point.propagation_ps) ||
            !finite_non_negative(point.service_ps) || !finite_non_negative(point.completion_ps) ||
            !finite_non_negative(point.backpressure_ps) ||
            !finite_positive(point.effective_bandwidth_gbps) ||
            point.condition.concurrent_flow_count == 0 || point.condition.collective_rounds == 0) {
            return invalid("NETWORK_PROFILE_POINT_INVALID",
                           "network timing point has invalid range, unit, or cost",
                           "points[" + std::to_string(index) + "]");
        }
        if (point.condition.collective_type.empty() || point.condition.algorithm.empty() ||
            (!profile.supported_collectives.empty() &&
             std::none_of(
                 profile.supported_collectives.begin(), profile.supported_collectives.end(),
                 [&](const auto &collective) {
                     return lower_copy(collective) == lower_copy(point.condition.collective_type);
                 })) ||
            point.condition.domain_kind != profile.domain_kind ||
            point.condition.domain_id != profile.domain_id ||
            (!point.condition.gpu_model.empty() &&
             point.condition.gpu_model != profile.gpu_model) ||
            (!point.condition.node_topology.empty() &&
             point.condition.node_topology != profile.node_topology) ||
            (!point.condition.topology_id.empty() &&
             point.condition.topology_id != profile.topology_id) ||
            (!point.condition.link_id.empty() && point.condition.link_id != profile.link_id) ||
            (!point.condition.calibration_basis.empty() &&
             point.condition.calibration_basis != profile.calibration_basis) ||
            point.condition.kv_handoff !=
                (lower_copy(point.condition.collective_type) == "kv_handoff")) {
            return conflict("NETWORK_PROFILE_POINT_IDENTITY_CONFLICT",
                            "network point collective and domain identity conflicts with profile",
                            "points[" + std::to_string(index) + "]");
        }
    }
    for (size_t lhs_index = 0; lhs_index < profile.points.size(); ++lhs_index) {
        for (size_t rhs_index = lhs_index + 1; rhs_index < profile.points.size(); ++rhs_index) {
            if (network_point_ranges_overlap(profile.points[lhs_index],
                                             profile.points[rhs_index])) {
                return conflict("NETWORK_PROFILE_RANGE_OVERLAP",
                                "network timing ranges with identical conditions must not overlap",
                                "points[" + std::to_string(lhs_index) + "]");
            }
        }
    }
    return contract_success();
}

ContractResult validate_network_profile_ids(const std::vector<NetworkResourceProfile> &profiles) {
    std::set<std::string> ids;
    for (size_t index = 0; index < profiles.size(); ++index) {
        auto valid = validate_network_resource_profile(profiles[index]);
        if (!valid.succeeded())
            return valid;
        if (!ids.insert(profiles[index].profile_id).second) {
            return conflict("NETWORK_PROFILE_ID_DUPLICATE", "network profile ids must be unique",
                            "profiles[" + std::to_string(index) + "].profile_id");
        }
    }
    return contract_success();
}

NetworkProfileSelection select_network_resource_profile(const NetworkResourceProfile &profile,
                                                        const NetworkProfileCondition &input,
                                                        const bool allow_portable_fallback) {
    NetworkProfileSelection selection;
    selection.profile_id = profile.profile_id;
    selection.calibration_basis = profile.calibration_basis;
    selection.input = input;
    selection.input.collective_type = lower_copy(input.collective_type);
    selection.evidence = profile.evidence;
    const auto valid = validate_network_resource_profile(profile);
    if (!valid.succeeded()) {
        selection.result = valid;
        selection.reason = "profile_invalid";
        return selection;
    }
    if (!network_identity_matches(profile, selection.input)) {
        selection.result = invalid("NETWORK_PROFILE_IDENTITY_MISMATCH",
                                   "domain, GPU, topology, node, or link identity does not match",
                                   "condition.identity");
        selection.reason = "identity_mismatch_fail_closed";
        return selection;
    }
    if (selection.input.concurrent_flow_count == 0 || selection.input.collective_rounds == 0) {
        selection.result = invalid("NETWORK_PROFILE_CONDITION_INVALID",
                                   "network profile concurrency and round counts must be positive",
                                   "condition.concurrent_flow_count");
        selection.reason = "condition_count_invalid_fail_closed";
        return selection;
    }
    std::vector<const NetworkTimingPoint *> candidates;
    for (const auto &point : profile.points) {
        if (network_point_categories_match(point, selection.input))
            candidates.push_back(&point);
    }
    if (candidates.empty()) {
        selection.result =
            invalid("NETWORK_PROFILE_COLLECTIVE_MISMATCH",
                    "collective, algorithm, flow, or KV handoff condition is not covered",
                    "condition.collective_type");
        selection.reason = "collective_mismatch_fail_closed";
        return selection;
    }
    // Exact singleton measurements take precedence over any covering range.
    // Otherwise a valid ranged bucket appearing first would make selection
    // order change the result for a byte size that has its own measurement.
    for (const auto *candidate : candidates) {
        const auto low = candidate->message_min_bytes;
        const auto high = candidate->message_max_bytes;
        if (selection.input.message_bytes >= low && selection.input.message_bytes <= high &&
            low == high) {
            selection.kind = ProfileSelectionKind::Exact;
            selection.point = *candidate;
            selection.result = contract_success();
            selection.reason = "exact_message_bucket";
            return selection;
        }
    }
    for (const auto *candidate : candidates) {
        const auto low = candidate->message_min_bytes;
        const auto high = candidate->message_max_bytes;
        if (selection.input.message_bytes >= low && selection.input.message_bytes <= high &&
            low < high) {
            selection.kind = ProfileSelectionKind::Interpolated;
            selection.point = *candidate;
            selection.point.condition.message_bytes = selection.input.message_bytes;
            const auto reference_bytes = candidate->condition.message_bytes;
            const double scale = static_cast<double>(selection.input.message_bytes) /
                                 static_cast<double>(std::max<uint64_t>(1, reference_bytes));
            selection.point.serialization_ps *= scale;
            selection.point.service_ps *= scale;
            selection.result = contract_success();
            selection.reason = "bounded_message_interpolation";
            return selection;
        }
    }
    if (candidates.size() >= 2) {
        std::vector<const NetworkTimingPoint *> ordered = candidates;
        std::sort(ordered.begin(), ordered.end(), [](const auto *lhs, const auto *rhs) {
            const auto left = lhs->condition.message_bytes != 0 ? lhs->condition.message_bytes
                                                                : lhs->message_min_bytes;
            const auto right = rhs->condition.message_bytes != 0 ? rhs->condition.message_bytes
                                                                 : rhs->message_min_bytes;
            return left < right;
        });
        for (size_t index = 1; index < ordered.size(); ++index) {
            const auto low = ordered[index - 1]->condition.message_bytes != 0
                                 ? ordered[index - 1]->condition.message_bytes
                                 : ordered[index - 1]->message_min_bytes;
            const auto high = ordered[index]->condition.message_bytes != 0
                                  ? ordered[index]->condition.message_bytes
                                  : ordered[index]->message_min_bytes;
            if (low < selection.input.message_bytes && selection.input.message_bytes < high) {
                if (ordered[index - 1]->timing_scope != ordered[index]->timing_scope) {
                    selection.result = invalid("NETWORK_PROFILE_TIMING_SCOPE_MISMATCH",
                                               "interpolation cannot mix timing scopes",
                                               "points.timing_scope");
                    selection.reason = "timing_scope_mismatch_fail_closed";
                    return selection;
                }
                selection.kind = ProfileSelectionKind::Interpolated;
                selection.point =
                    interpolate_network(*ordered[index - 1], *ordered[index], selection.input);
                selection.result = contract_success();
                selection.reason = "bounded_message_interpolation";
                return selection;
            }
        }
    }
    if (allow_portable_fallback) {
        selection.kind = ProfileSelectionKind::PortableFallback;
        selection.result = contract_success();
        selection.reason = "message_out_of_range_portable_fallback";
        return selection;
    }
    selection.result = invalid("NETWORK_PROFILE_RANGE_UNSUPPORTED",
                               "message size is outside the declared network profile range",
                               "condition.message_bytes");
    selection.reason = "range_out_of_range_fail_closed";
    return selection;
}

ContractResult apply_network_profile_to_binding(const NetworkProfileSelection &selection,
                                                Fabric::ModuleBindingSpec &binding) {
    if (!selection.result.succeeded())
        return selection.result;
    if (selection.profile_id.empty()) {
        return invalid("NETWORK_PROFILE_SELECTION_INVALID", "network selection has no profile id",
                       "selection.profile_id");
    }
    auto &params = binding.override_params;
    params["profile_id"] = selection.profile_id;
    params["profile_selection"] = to_string(selection.kind);
    params["profile_domain_id"] = selection.input.domain_id;
    params["profile_domain_kind"] = selection.input.domain_kind;
    params["profile_gpu_model"] = selection.input.gpu_model;
    params["profile_topology_id"] = selection.input.topology_id;
    params["profile_link_id"] = selection.input.link_id;
    params["profile_node_topology"] = selection.input.node_topology;
    params["profile_collective_type"] = lower_copy(selection.input.collective_type);
    params["profile_algorithm"] = selection.input.algorithm;
    params["profile_concurrent_streams"] = selection.input.concurrent_streams ? "true" : "false";
    params["profile_concurrent_flow_count"] = std::to_string(selection.input.concurrent_flow_count);
    params["profile_collective_rounds"] = std::to_string(selection.input.collective_rounds);
    params["profile_kv_handoff"] = selection.input.kv_handoff ? "true" : "false";
    params["profile_reference_bytes"] = std::to_string(selection.input.message_bytes);
    if (selection.kind != ProfileSelectionKind::PortableFallback) {
        // A synthesized interpolation point is valid only for the request
        // that selected it.  Do not persist the source bucket union into a
        // reusable module binding.
        params["profile_message_min_bytes"] = std::to_string(selection.input.message_bytes);
        params["profile_message_max_bytes"] = std::to_string(selection.input.message_bytes);
    }
    params["profile_asset_id"] = selection.evidence.asset_id;
    params["profile_asset_sha256"] = selection.evidence.asset_sha256;
    params["profile_source_id"] = selection.evidence.provenance.source_id;
    params["profile_generation_path"] = selection.evidence.provenance.generation_path;
    params["profile_source_mode"] = to_string(selection.evidence.provenance.source_mode);
    params["profile_calibration_level"] =
        to_string(selection.evidence.provenance.calibration_level);
    auto claim_scope = selection.kind == ProfileSelectionKind::PortableFallback
                           ? to_string(AllowedClaimScope::Exploratory)
                           : to_string(selection.evidence.provenance.allowed_claim_scope);
    if (selection.kind != ProfileSelectionKind::PortableFallback &&
        selection.evidence.provenance.source_mode == TraceSourceMode::RealTrace &&
        (selection.evidence.provenance.allowed_claim_scope ==
             AllowedClaimScope::CalibratedPrediction ||
         selection.evidence.provenance.allowed_claim_scope ==
             AllowedClaimScope::HeldOutValidation)) {
        claim_scope = S8::kClaimAwaitingCalibration;
    }
    params["profile_claim_scope"] = claim_scope;
    params["profile_calibration_basis"] = selection.calibration_basis;
    if (selection.kind != ProfileSelectionKind::PortableFallback) {
        params["profile_timing_scope"] = selection.point.timing_scope;
        params["profile_serialization_ps"] = number(selection.point.serialization_ps);
        params["profile_queueing_ps"] = number(selection.point.queueing_ps);
        params["profile_propagation_ps"] = number(selection.point.propagation_ps);
        params["profile_service_ps"] = number(selection.point.service_ps);
        params["profile_completion_ps"] = number(selection.point.completion_ps);
        params["profile_backpressure_ps"] = number(selection.point.backpressure_ps);
        params["profile_effective_bandwidth_gbps"] =
            number(selection.point.effective_bandwidth_gbps);
    } else {
        // A binding can be reused for a request that falls outside the
        // calibrated buckets.  Remove every point-specific timing value so
        // GenericFabricModule cannot accidentally execute stale calibrated
        // costs while the selection is marked portable.
        params.erase("profile_message_min_bytes");
        params.erase("profile_message_max_bytes");
        params.erase("profile_reference_bytes");
        params.erase("profile_serialization_ps");
        params.erase("profile_queueing_ps");
        params.erase("profile_propagation_ps");
        params.erase("profile_service_ps");
        params.erase("profile_completion_ps");
        params.erase("profile_backpressure_ps");
        params.erase("profile_effective_bandwidth_gbps");
    }
    return contract_success();
}

ContractResult validate_profile_evidence_binding(const ProfileEvidenceBinding &binding,
                                                 const S8::CalibrationAssetRecord &asset,
                                                 const S8::RunManifest &manifest) {
    auto manifest_valid = S8::validate_run_manifest(manifest);
    if (!manifest_valid.succeeded())
        return manifest_valid;
    auto valid = validate_evidence(binding, "binding");
    if (!valid.succeeded())
        return valid;
    if (binding.asset_id != asset.asset_id || binding.asset_sha256 != asset.sha256) {
        return conflict("PROFILE_ASSET_IDENTITY_CONFLICT",
                        "profile evidence does not match the bound calibration asset", "asset");
    }
    auto asset_valid = S8::validate_calibration_asset_records({asset}, false);
    if (!asset_valid.succeeded())
        return asset_valid;
    if (asset.source_mode != binding.provenance.source_mode ||
        asset.source_id != binding.provenance.source_id ||
        asset.source_mode != manifest.provenance.source_mode ||
        asset.source_id != manifest.provenance.source_id || asset.model_id != manifest.model_id ||
        asset.model_version != manifest.model_version ||
        asset.engine != manifest.engine_semantic_version || asset.topology != manifest.topology ||
        asset.hardware_environment != manifest.gpu_model) {
        return conflict("PROFILE_RUN_PROVENANCE_CONFLICT",
                        "profile asset and run manifest provenance are not consistent",
                        "run_manifest");
    }
    if (asset.source_mode != TraceSourceMode::RealTrace &&
        (asset.allowed_claim_scope == "calibrated_prediction" ||
         asset.allowed_claim_scope == "held_out_validation")) {
        return conflict("PROFILE_ASSET_CLAIM_UPGRADE",
                        "offline profile assets cannot be promoted to real-system claims",
                        "asset.allowed_claim_scope");
    }
    return contract_success();
}

ProfileRunBinding bind_profile_to_run(const std::string &profile_id,
                                      const std::string &profile_schema_version,
                                      const ProfileEvidenceBinding &binding,
                                      const S8::CalibrationAssetRecord &asset,
                                      const S8::RunManifest &manifest, ContractResult &result) {
    result = validate_profile_evidence_binding(binding, asset, manifest);
    ProfileRunBinding output;
    output.profile_id = profile_id;
    output.profile_schema_version = profile_schema_version;
    output.asset_id = binding.asset_id;
    output.asset_sha256 = binding.asset_sha256;
    output.run_id = manifest.run_id;
    output.package_id = manifest.package_id;
    output.experiment_id = manifest.experiment_id;
    output.physical_run_id = manifest.physical_run_id;
    output.provenance = binding.provenance;
    output.effective_claim_scope = "awaiting_calibration";
    // Claim promotion requires the complete CA-1 workflow decision and its
    // authenticated asset set. This profile binding API receives neither, so
    // it must remain fail-closed at the awaiting-calibration boundary.
    return output;
}

std::string canonical_device_performance_profile(const DevicePerformanceProfile &profile) {
    std::ostringstream out;
    out << "{\"schema_version\":\"" << escape_json_string(profile.schema_version)
        << "\",\"profile_id\":\"" << escape_json_string(profile.profile_id) << "\",\"gpu_model\":\""
        << escape_json_string(profile.gpu_model) << "\",\"device_id\":\""
        << escape_json_string(profile.device_id) << "\",\"dtype\":\""
        << escape_json_string(profile.dtype) << "\",\"calibration_basis\":\""
        << escape_json_string(profile.calibration_basis) << "\",\"points\":[";
    for (size_t index = 0; index < profile.points.size(); ++index) {
        if (index != 0)
            out << ',';
        const auto &point = profile.points[index];
        out << "{\"point_id\":\"" << escape_json_string(point.point_id)
            << "\",\"operator_family\":\"" << escape_json_string(point.condition.operator_family)
            << "\",\"stage\":\"" << escape_json_string(point.condition.stage)
            << "\",\"execution_signature\":\"" << escape_json_string(point.condition.execution_signature)
            << "\",\"m\":" << point.condition.m
            << ",\"compute_service_ps\":" << number(point.compute_service_ps)
            << ",\"memory_service_ps\":" << number(point.memory_service_ps)
            << ",\"service_scale\":" << number(point.service_scale) << "}";
    }
    out << "]}";
    return out.str();
}

std::string canonical_network_resource_profile(const NetworkResourceProfile &profile) {
    std::ostringstream out;
    out << "{\"schema_version\":\"" << escape_json_string(profile.schema_version)
        << "\",\"profile_id\":\"" << escape_json_string(profile.profile_id) << "\",\"domain_id\":\""
        << escape_json_string(profile.domain_id) << "\",\"domain_kind\":\""
        << escape_json_string(profile.domain_kind) << "\",\"gpu_model\":\""
        << escape_json_string(profile.gpu_model) << "\",\"topology_id\":\""
        << escape_json_string(profile.topology_id) << "\",\"points\":[";
    for (size_t index = 0; index < profile.points.size(); ++index) {
        if (index != 0)
            out << ',';
        const auto &point = profile.points[index];
        out << "{\"point_id\":\"" << escape_json_string(point.point_id)
            << "\",\"collective_type\":\"" << escape_json_string(point.condition.collective_type)
            << "\",\"message_min_bytes\":" << point.message_min_bytes
            << ",\"message_max_bytes\":" << point.message_max_bytes
            << ",\"serialization_ps\":" << number(point.serialization_ps)
            << ",\"queueing_ps\":" << number(point.queueing_ps)
            << ",\"backpressure_ps\":" << number(point.backpressure_ps);
        if (point.timing_scope != "unspecified")
            out << ",\"timing_scope\":\"" << escape_json_string(point.timing_scope) << "\"";
        out << "}";
    }
    out << "]}";
    return out.str();
}

} // namespace TileSim::Core
