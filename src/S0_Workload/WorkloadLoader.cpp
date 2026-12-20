#include "Core/DenseModelExecution.h"
#include "S0_Workload/WorkloadLoader.h"
#include "Core/JsonValue.h"
#include "Core/TextSupport.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <random>
#include <stdexcept>
#include <unordered_map>

namespace TileSim {
namespace Workload {

namespace {

using TileSim::Core::get_number;
using TileSim::Core::get_bool;
using TileSim::Core::get_string;
using TileSim::Core::get_string_array;
using TileSim::Core::JsonObject;
using TileSim::Core::JsonParser;
using TileSim::Core::JsonValue;

std::vector<uint64_t> get_uint64_array(const JsonObject &object, const std::string &key) {
    std::vector<uint64_t> values;
    const auto found = object.find(key);
    if (found == object.end()) {
        return values;
    }
    if (!found->second.is_array()) {
        throw std::runtime_error(key + " must be an array");
    }
    for (const auto &value : found->second.as_array()) {
        if (!value.is_number()) {
            throw std::runtime_error(key + " entries must be non-negative integers");
        }
        const double number = value.as_number();
        if (!std::isfinite(number) || number < 0.0 || std::floor(number) != number ||
            number >= static_cast<double>(std::numeric_limits<uint64_t>::max())) {
            throw std::runtime_error(key + " entries must be non-negative integers");
        }
        values.push_back(static_cast<uint64_t>(number));
    }
    return values;
}

TileSim::Core::TraceProvenance parse_trace_provenance(const JsonObject &object) {
    TileSim::Core::TraceProvenance provenance;
    const auto provenance_it = object.find("trace_provenance");
    if (provenance_it == object.end() || !provenance_it->second.is_object()) {
        return provenance;
    }

    const JsonObject& provenance_object = provenance_it->second.as_object();
    provenance.source_mode = TileSim::Core::trace_source_mode_from_string(
        get_string(provenance_object, "source_mode", ""));
    provenance.calibration_level = TileSim::Core::calibration_level_from_string(
        get_string(provenance_object, "calibration_level", ""));
    provenance.allowed_claim_scope = TileSim::Core::allowed_claim_scope_from_string(
        get_string(provenance_object, "allowed_claim_scope", ""));
    provenance.source_id = get_string(provenance_object, "source_id");
    provenance.generation_path = get_string(provenance_object, "generation_path");
    provenance.capture_or_generation_time =
        get_string(provenance_object, "capture_or_generation_time");
    provenance.upstream_tooling = get_string(provenance_object, "upstream_tooling");
    provenance.trace_kind = get_string(provenance_object, "trace_kind");
    provenance.notes = get_string_array(provenance_object, "notes");
    return provenance;
}

RuntimeConfig parse_runtime_config(const JsonObject& object) {
    RuntimeConfig config;
    config.kv_capacity_tokens = static_cast<uint64_t>(get_number(object, "kv_capacity_tokens", 0));
    config.initial_kv_tokens = static_cast<uint64_t>(get_number(object, "initial_kv_tokens", 0));
    config.max_active_requests = static_cast<uint64_t>(get_number(object, "max_active_requests", 0));
    config.max_batch_size = static_cast<uint64_t>(get_number(object, "max_batch_size", 0));
    config.batch_scheduler = get_string(object, "batch_scheduler", "decode_priority");
    config.pd_handoff_delay_ps = static_cast<uint64_t>(get_number(object, "pd_handoff_delay_ps", 0));
    config.runtime_service_profile_id = get_string(object, "runtime_service_profile_id", "");
    config.request_boundary_cost = Core::parse_request_boundary_cost(object);
    for (const auto &[key, target] : {std::pair<const char *, uint64_t *>{
             "runtime_prefill_service_ps", &config.runtime_prefill_service_ps},
             {"runtime_decode_service_ps", &config.runtime_decode_service_ps},
             {"runtime_prefill_dispatch_ps", &config.runtime_prefill_dispatch_ps},
             {"runtime_decode_dispatch_ps", &config.runtime_decode_dispatch_ps}}) {
        const double value = get_number(object, key, 0);
        if (!std::isfinite(value) || value < 0 || value > 1000000000000.0 ||
            std::floor(value) != value)
            throw std::runtime_error(std::string("RUNTIME_SERVICE_INVALID: ") + key);
        *target = static_cast<uint64_t>(value);
    }
    config.pd_handoff_queue_service_ps =
        static_cast<uint64_t>(get_number(object, "pd_handoff_queue_service_ps", 0));
    config.kv_page_size_tokens = static_cast<uint64_t>(get_number(object, "kv_page_size_tokens", 16));
    config.kv_fragmentation_overhead = get_number(object, "kv_fragmentation_overhead", 0.0);
    config.kv_admission_watermark = get_number(object, "kv_admission_watermark", 1.0);
    config.pressure_policy = get_string(object, "pressure_policy", "disabled");
    config.swap_endpoint = get_string(object, "swap_endpoint", "");
    const double swap_capacity = get_number(object, "swap_capacity_bytes", 0);
    if (!std::isfinite(swap_capacity) || swap_capacity < 0 || swap_capacity > 9007199254740991.0 ||
        std::floor(swap_capacity) != swap_capacity)
        throw std::runtime_error("RUNTIME_SWAP_CAPACITY_INVALID");
    config.swap_capacity_bytes = static_cast<uint64_t>(swap_capacity);
    config.long_context_threshold_tokens =
        static_cast<uint64_t>(get_number(object, "long_context_threshold_tokens", 2048));
    config.decode_penalty_per_threshold = get_number(object, "decode_penalty_per_threshold", 0.10);
    config.default_tp_degree = static_cast<int>(get_number(object, "default_tp_degree", 1));
    config.default_participants = get_string_array(object, "default_participants");
    config.prefill_collective_type = get_string(object, "prefill_collective_type", "AllGather");
    config.decode_collective_type = get_string(object, "decode_collective_type", "AllReduce");
    config.prefill_message_size_bytes =
        static_cast<uint64_t>(get_number(object, "prefill_message_size_bytes", 0));
    config.decode_message_size_bytes =
        static_cast<uint64_t>(get_number(object, "decode_message_size_bytes", 0));
    config.kv_tokens_per_prompt_token = get_number(object, "kv_tokens_per_prompt_token", 1.0);
    config.min_kv_tokens_per_request =
        static_cast<uint64_t>(get_number(object, "min_kv_tokens_per_request", 1));
    const auto batch_tokens = object.count("max_batch_tokens")
        ? object.at("max_batch_tokens").as_number() : 0;
    if (!std::isfinite(batch_tokens) || batch_tokens < 0.0 ||
        batch_tokens > 9007199254740991.0 || std::floor(batch_tokens) != batch_tokens)
        throw std::invalid_argument("max_batch_tokens must be a nonnegative exact integer");
    config.max_batch_tokens = static_cast<uint64_t>(batch_tokens);
    config.chunked_prefill_tokens =
        static_cast<uint64_t>(get_number(object, "chunked_prefill_tokens", 0));
    config.prefill_decode_separation =
        get_bool(object, "prefill_decode_separation", false);
    return config;
}

RequestRecord parse_request_record(const JsonObject& object) {
    RequestRecord request;
    request.request_id = get_string(object, "request_id");
    request.model_id = get_string(object, "model_id");
    request.arrival_time_ps = static_cast<uint64_t>(get_number(object, "arrival_time_ps", 0));
    request.prompt_tokens = static_cast<uint64_t>(get_number(object, "prompt_tokens", 0));
    request.decode_tokens = static_cast<uint64_t>(get_number(object, "decode_tokens", 0));
    request.priority_class = static_cast<int>(get_number(object, "priority_class", 0));
    request.burst_id = get_string(object, "burst_id");
    request.disaggregation_group_id = get_string(object, "disaggregation_group_id");
    request.kv_handoff_id = get_string(object, "kv_handoff_id");
    request.business_group_id = get_string(object, "business_group_id");
    request.prefix_source_request_id = get_string(object, "prefix_source_request_id");
    request.automatic_prefix_cache = get_bool(object, "automatic_prefix_cache", false);
    request.prompt_token_ids = get_uint64_array(object, "prompt_token_ids");
    request.prefix_reuse_tokens =
        static_cast<uint64_t>(get_number(object, "prefix_reuse_tokens", 0));
    request.moe_routing_mode = get_string(object, "moe_routing_mode", "not_applicable");
    request.observed_expert_assignments =
        get_uint64_array(object, "observed_expert_assignments");
    return request;
}

SyntheticProfile parse_synthetic_profile(const JsonObject& object) {
    SyntheticProfile profile;
    profile.seed = static_cast<uint64_t>(get_number(object, "seed", 1));
    profile.request_count = static_cast<uint64_t>(get_number(object, "request_count", 0));
    profile.request_id_prefix = get_string(object, "request_id_prefix", "req");
    profile.model_id = get_string(object, "model_id", "llama");
    profile.start_time_ps = static_cast<uint64_t>(get_number(object, "start_time_ps", 0));
    profile.base_interarrival_ps = static_cast<uint64_t>(get_number(object, "base_interarrival_ps", 1));
    profile.burst_size = static_cast<uint64_t>(get_number(object, "burst_size", 1));
    profile.burst_gap_ps = static_cast<uint64_t>(get_number(object, "burst_gap_ps", 0));
    profile.arrival_jitter_ps = static_cast<uint64_t>(get_number(object, "arrival_jitter_ps", 0));
    profile.prompt_tokens_min = static_cast<uint64_t>(get_number(object, "prompt_tokens_min", 128));
    profile.prompt_tokens_max = static_cast<uint64_t>(get_number(object, "prompt_tokens_max", static_cast<double>(profile.prompt_tokens_min)));
    profile.decode_tokens_min = static_cast<uint64_t>(get_number(object, "decode_tokens_min", 0));
    profile.decode_tokens_max = static_cast<uint64_t>(get_number(object, "decode_tokens_max", static_cast<double>(profile.decode_tokens_min)));
    profile.priority_class_min = static_cast<int>(get_number(object, "priority_class_min", 0));
    profile.priority_class_max = static_cast<int>(get_number(object, "priority_class_max", profile.priority_class_min));
    return profile;
}

InputMode input_mode_from_string(const std::string& value) {
    if (value == "synthetic") {
        return InputMode::Synthetic;
    }
    return InputMode::Replay;
}

TileSim::Core::TraceProvenance build_synthetic_s0_provenance(const std::string& source_id) {
    TileSim::Core::TraceProvenance provenance;
    provenance.source_mode = TileSim::Core::TraceSourceMode::SyntheticTrace;
    provenance.calibration_level = TileSim::Core::CalibrationLevel::Uncalibrated;
    provenance.allowed_claim_scope = TileSim::Core::AllowedClaimScope::Exploratory;
    provenance.source_id = source_id;
    provenance.generation_path = "s0.synthetic_profile";
    provenance.capture_or_generation_time = "deterministic_generation";
    provenance.upstream_tooling = "TileSim SyntheticGenerator";
    provenance.trace_kind = "s0_workload";
    provenance.notes.push_back("Synthetic workload trace; use for consistency and exploratory studies, not held-out validation.");
    return provenance;
}

void validate_declared_synthetic_s0_provenance(const TileSim::Core::TraceProvenance &provenance) {
    if (provenance.source_mode != TileSim::Core::TraceSourceMode::SyntheticTrace ||
        provenance.calibration_level != TileSim::Core::CalibrationLevel::Uncalibrated ||
        provenance.allowed_claim_scope != TileSim::Core::AllowedClaimScope::Exploratory) {
        throw std::runtime_error(
            "S0 synthetic_profile trace_provenance must declare synthetic_trace, "
            "uncalibrated, and exploratory evidence");
    }
    if (provenance.trace_kind != "s0_workload") {
        throw std::runtime_error(
            "S0 synthetic_profile trace_provenance must use trace_kind s0_workload");
    }
    const bool has_empty_note =
        std::any_of(provenance.notes.begin(), provenance.notes.end(),
                    [](const std::string &note) { return note.empty(); });
    if (provenance.source_id.empty() || provenance.generation_path.empty() ||
        provenance.capture_or_generation_time.empty() || provenance.upstream_tooling.empty() ||
        provenance.notes.empty() || has_empty_note) {
        throw std::runtime_error(
            "S0 synthetic_profile declared trace_provenance must provide complete source identity, "
            "generation, tooling, and notes fields");
    }
}

} // namespace

WorkloadTraceArtifact SyntheticGenerator::generate_with_provenance(const SyntheticProfile& profile,
                                                                   const RuntimeConfig& runtime_config,
                                                                   const std::string& trace_name,
                                                                   const std::string& source_id) const {
    if (profile.request_count == 0) {
        throw std::runtime_error("synthetic workload profile request_count must be positive");
    }
    if (profile.prompt_tokens_min > profile.prompt_tokens_max) {
        throw std::runtime_error("synthetic workload profile has invalid prompt token bounds");
    }
    if (profile.decode_tokens_min > profile.decode_tokens_max) {
        throw std::runtime_error("synthetic workload profile has invalid decode token bounds");
    }
    if (profile.priority_class_min > profile.priority_class_max) {
        throw std::runtime_error("synthetic workload profile has invalid priority bounds");
    }

    WorkloadTraceArtifact artifact;
    WorkloadTrace& trace = artifact.trace;
    trace.trace_name = trace_name.empty() ? "s0_synthetic_workload" : trace_name;
    trace.input_mode = InputMode::Synthetic;
    trace.runtime_config = runtime_config;
    trace.generator_name = "synthetic_profile";

    std::mt19937_64 rng(profile.seed);
    std::uniform_int_distribution<uint64_t> prompt_dist(profile.prompt_tokens_min, profile.prompt_tokens_max);
    std::uniform_int_distribution<uint64_t> decode_dist(profile.decode_tokens_min, profile.decode_tokens_max);
    std::uniform_int_distribution<int> priority_dist(profile.priority_class_min, profile.priority_class_max);
    std::uniform_int_distribution<uint64_t> jitter_dist(
        0, profile.arrival_jitter_ps == 0 ? 0 : profile.arrival_jitter_ps);

    const uint64_t safe_burst_size = profile.burst_size == 0 ? 1 : profile.burst_size;
    uint64_t previous_arrival_time_ps = profile.start_time_ps;

    for (uint64_t index = 0; index < profile.request_count; ++index) {
        const uint64_t burst_index = index / safe_burst_size;
        const uint64_t burst_offset = index % safe_burst_size;
        const uint64_t burst_stride_ps =
            safe_burst_size * profile.base_interarrival_ps + profile.burst_gap_ps;
        uint64_t arrival_time_ps =
            profile.start_time_ps + burst_index * burst_stride_ps + burst_offset * profile.base_interarrival_ps;
        arrival_time_ps += jitter_dist(rng);
        if (index > 0 && arrival_time_ps < previous_arrival_time_ps) {
            arrival_time_ps = previous_arrival_time_ps;
        }
        previous_arrival_time_ps = arrival_time_ps;

        RequestRecord request;
        request.request_id = profile.request_id_prefix + "_" + std::to_string(index);
        request.model_id = profile.model_id;
        request.arrival_time_ps = arrival_time_ps;
        request.prompt_tokens = prompt_dist(rng);
        request.decode_tokens = decode_dist(rng);
        request.priority_class = priority_dist(rng);
        request.burst_id = "burst_" + std::to_string(burst_index);
        trace.requests.push_back(request);
    }

    WorkloadLoader::validate_trace(trace);
    artifact.provenance = build_synthetic_s0_provenance(source_id);
    trace.trace_provenance = artifact.provenance;
    return artifact;
}

WorkloadTrace SyntheticGenerator::generate(const SyntheticProfile& profile,
                                           const RuntimeConfig& runtime_config,
                                           const std::string& trace_name) const {
    return generate_with_provenance(profile, runtime_config, trace_name).trace;
}

WorkloadTraceArtifact WorkloadLoader::load_with_provenance_from_file(const std::string& path) const {
    const JsonValue root = JsonParser(TileSim::Core::read_text_file_or_throw(path)).parse();
    if (!root.is_object()) {
        throw std::runtime_error("S0 workload root must be an object");
    }
    const JsonObject& object = root.as_object();

    const auto runtime_it = object.find("runtime_config");
    if (runtime_it == object.end() || !runtime_it->second.is_object()) {
        throw std::runtime_error("S0 workload missing runtime_config");
    }
    const RuntimeConfig runtime_config = parse_runtime_config(runtime_it->second.as_object());

    WorkloadTraceArtifact artifact;
    WorkloadTrace& trace = artifact.trace;
    trace.trace_name = get_string(object, "trace_name", "s0_workload_trace");
    trace.input_mode = input_mode_from_string(get_string(object, "mode", "replay"));
    trace.runtime_config = runtime_config;
    trace.source_name = path;
    trace.engine_type = get_string(object, "engine_type", "legacy_generic");
    trace.engine_semantic_version =
        get_string(object, "engine_semantic_version", "legacy_generic.v1");
    trace.requested_features = get_string_array(object, "requested_features");
    trace.dense_execution = TileSim::Core::parse_dense_execution_profile(object, /*permit_runtime_work=*/true);
    trace.runtime_interruptions = TileSim::Core::parse_runtime_interruptions(object);
    trace.runtime_replay = TileSim::Core::parse_runtime_replay(object);
    artifact.provenance = parse_trace_provenance(object);

    const auto synthetic_it = object.find("synthetic_profile");
    const auto requests_it = object.find("requests");

    if (synthetic_it != object.end()) {
        if (synthetic_it == object.end() || !synthetic_it->second.is_object()) {
            throw std::runtime_error("S0 synthetic workload missing synthetic_profile");
        }
        const auto provenance_it = object.find("trace_provenance");
        const bool has_declared_provenance =
            provenance_it != object.end() && provenance_it->second.is_object();
        const TileSim::Core::TraceProvenance declared_provenance = artifact.provenance;
        const SyntheticProfile profile = parse_synthetic_profile(synthetic_it->second.as_object());
        const std::string engine_type = trace.engine_type;
        const std::string engine_semantic_version = trace.engine_semantic_version;
        const auto dense_execution = trace.dense_execution;
        const auto runtime_interruptions = trace.runtime_interruptions;
        const auto runtime_replay = trace.runtime_replay;
        const std::vector<std::string> requested_features = trace.requested_features;
        const std::string trace_name = trace.trace_name;
        SyntheticGenerator generator;
        artifact =
            generator.generate_with_provenance(profile, runtime_config, trace_name, path);
        artifact.trace.engine_type = engine_type;
        artifact.trace.engine_semantic_version = engine_semantic_version;
        artifact.trace.requested_features = requested_features;
        artifact.trace.dense_execution = dense_execution;
        artifact.trace.runtime_interruptions = runtime_interruptions;
        artifact.trace.runtime_replay = runtime_replay;
        if (has_declared_provenance) {
            validate_declared_synthetic_s0_provenance(declared_provenance);
            artifact.provenance = declared_provenance;
            artifact.trace.trace_provenance = declared_provenance;
        }
        artifact.trace.source_name = path;
        validate_trace(artifact.trace);
        return artifact;
    }

    if (requests_it == object.end() || !requests_it->second.is_array()) {
        throw std::runtime_error("S0 workload missing requests");
    }
    for (const auto& request_value : requests_it->second.as_array()) {
        if (!request_value.is_object()) {
            continue;
        }
        trace.requests.push_back(parse_request_record(request_value.as_object()));
    }
    validate_trace(trace);
    if (artifact.provenance.trace_kind.empty()) {
        artifact.provenance.trace_kind = "s0_workload";
    }
    if (artifact.provenance.source_id.empty()) {
        artifact.provenance.source_id = path;
    }
    trace.trace_provenance = artifact.provenance;
    return artifact;
}

WorkloadTrace WorkloadLoader::load_from_file(const std::string& path) const {
    return load_with_provenance_from_file(path).trace;
}

void WorkloadLoader::validate_request(const RequestRecord& request) {
    if (request.request_id.empty()) {
        throw std::runtime_error("S0 workload request is missing request_id");
    }
    if (request.model_id.empty()) {
        throw std::runtime_error("S0 workload request " + request.request_id + " is missing model_id");
    }
    if (request.prompt_tokens == 0 && request.decode_tokens == 0) {
        throw std::runtime_error("S0 workload request " + request.request_id + " has no prompt or decode tokens");
    }
    if (request.prefix_reuse_tokens > request.prompt_tokens) {
        throw std::runtime_error("S0 workload request " + request.request_id +
                                 " has prefix reuse beyond prompt length");
    }
    if (request.disaggregation_group_id.empty() != request.kv_handoff_id.empty())
        throw std::runtime_error("S0 workload PD group and KV handoff identity must be paired");
    if (request.moe_routing_mode != "not_applicable" &&
        request.moe_routing_mode != "offline_observed" &&
        request.moe_routing_mode != "online_deferred") {
        throw std::runtime_error("S0 workload request " + request.request_id +
                                 " has unsupported moe_routing_mode");
    }
    if (request.moe_routing_mode == "offline_observed" &&
        request.observed_expert_assignments.empty()) {
        throw std::runtime_error("S0 workload request " + request.request_id +
                                 " requires observed expert assignments");
    }
}

void WorkloadLoader::validate_runtime_config(const RuntimeConfig& runtime_config) {
    if ((runtime_config.runtime_prefill_service_ps || runtime_config.runtime_prefill_dispatch_ps ||
         runtime_config.runtime_decode_dispatch_ps ||
         runtime_config.runtime_decode_service_ps) &&
        runtime_config.runtime_service_profile_id.empty())
        throw std::runtime_error("RUNTIME_SERVICE_PROFILE_ID_REQUIRED");
    if (runtime_config.kv_capacity_tokens == 0) {
        throw std::runtime_error("S0 runtime_config.kv_capacity_tokens must be positive");
    }
    if (runtime_config.max_active_requests == 0) {
        throw std::runtime_error("S0 runtime_config.max_active_requests must be positive");
    }
    if (runtime_config.max_batch_size == 0) {
        throw std::runtime_error("S0 runtime_config.max_batch_size must be positive");
    }
    if (runtime_config.batch_scheduler != "fifo" &&
        runtime_config.batch_scheduler != "decode_priority") {
        throw std::runtime_error("S0 runtime_config.batch_scheduler must be fifo or decode_priority");
    }
    if (runtime_config.default_tp_degree <= 0) {
        throw std::runtime_error("S0 runtime_config.default_tp_degree must be positive");
    }
    if (runtime_config.default_participants.empty()) {
        throw std::runtime_error("S0 runtime_config.default_participants must not be empty");
    }
    if (runtime_config.kv_tokens_per_prompt_token <= 0.0) {
        throw std::runtime_error("S0 runtime_config.kv_tokens_per_prompt_token must be positive");
    }
    if (runtime_config.min_kv_tokens_per_request == 0) {
        throw std::runtime_error("S0 runtime_config.min_kv_tokens_per_request must be positive");
    }
    if (runtime_config.kv_admission_watermark <= 0.0 || runtime_config.kv_admission_watermark > 1.0) {
        throw std::runtime_error("S0 runtime_config.kv_admission_watermark must be in (0, 1]");
    }
}

void WorkloadLoader::validate_trace(const WorkloadTrace& trace) {
    validate_runtime_config(trace.runtime_config);
    if (trace.engine_type.empty() || trace.engine_semantic_version.empty()) {
        throw std::runtime_error("S0 workload engine type and semantic version must be non-empty");
    }
    if ((trace.engine_type == "legacy_generic") !=
        (trace.engine_semantic_version == "legacy_generic.v1")) {
        throw std::runtime_error(
            "S0 legacy runtime identity must be legacy_generic/legacy_generic.v1");
    }
    if (trace.requests.empty()) {
        throw std::runtime_error("S0 workload has no requests");
    }

    std::unordered_map<std::string, bool> seen_request_ids;
    uint64_t previous_arrival_time_ps = 0;
    bool first_request = true;
    for (const auto& request : trace.requests) {
        validate_request(request);
        if (seen_request_ids.find(request.request_id) != seen_request_ids.end()) {
            throw std::runtime_error("S0 workload request " + request.request_id + " is duplicated");
        }
        seen_request_ids[request.request_id] = true;
        if (!first_request && request.arrival_time_ps < previous_arrival_time_ps) {
            throw std::runtime_error("S0 workload requests must be ordered by arrival_time_ps");
        }
        previous_arrival_time_ps = request.arrival_time_ps;
        first_request = false;
    }
}

} // namespace Workload
} // namespace TileSim
