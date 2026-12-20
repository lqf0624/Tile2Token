#include "LayerAdapterInternal.h"
#include "Core/TimeIntervals.h"
#include "Core/JsonValue.h"
#include "Core/TextSupport.h"

#include <algorithm>
#include <cmath>
#include <deque>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace TileSim::Core {

uint64_t effective_fabric_runtime_ps(const Fabric::ExecutionRecord& record) noexcept {
    const uint64_t elapsed_time_ps = record.finish_time_ps >= record.start_time_ps
                                         ? record.finish_time_ps - record.start_time_ps
                                         : 0;
    if (record.elapsed_time_includes_queue_delay) {
        return elapsed_time_ps;
    }
    if (record.queue_delay_ps > std::numeric_limits<uint64_t>::max() - elapsed_time_ps) {
        return std::numeric_limits<uint64_t>::max();
    }
    return elapsed_time_ps + record.queue_delay_ps;
}

uint64_t effective_fabric_busy_time_ps(const Fabric::ExecutionRecord& record) noexcept {
    const uint64_t elapsed_time_ps = record.finish_time_ps >= record.start_time_ps
                                         ? record.finish_time_ps - record.start_time_ps
                                         : 0;
    if (record.has_service_busy_time) {
        return record.service_busy_time_ps;
    }
    return elapsed_time_ps;
}

std::string layer_detail::normalize_fabric_request_id(const std::string& request_id) {
    const std::string collective_suffix = "::collective";
    if (request_id.size() > collective_suffix.size() &&
        request_id.compare(request_id.size() - collective_suffix.size(),
                           collective_suffix.size(),
                           collective_suffix) == 0) {
        return request_id.substr(0, request_id.size() - collective_suffix.size());
    }
    return request_id;
}

std::vector<std::pair<uint64_t, uint64_t>> layer_detail::explicit_queue_wait_intervals(
    const Fabric::ExecutionRecord& record) {
    std::map<std::pair<std::string, size_t>, std::deque<uint64_t>> pending;
    std::vector<std::pair<uint64_t, uint64_t>> intervals;
    for (const auto& event : record.execution_events) {
        const auto key = std::make_pair(event.link_id, event.attempt);
        if ((event.kind == Fabric::FabricEventKind::CreditWait || event.kind == Fabric::FabricEventKind::CapacityPressureStart)) {
            pending[key].push_back(event.time_ps);
        } else if ((event.kind == Fabric::FabricEventKind::Dequeue || event.kind == Fabric::FabricEventKind::CapacityPressureEnd)) {
            auto found = pending.find(key);
            if (found == pending.end() || found->second.empty())
                continue;
            const auto wait_start = found->second.front();
            found->second.pop_front();
            if (event.time_ps > wait_start)
                intervals.emplace_back(wait_start, event.time_ps);
        }
    }
    return intervals;
}

namespace {

struct DomainUtilizationAccumulator {
    uint64_t record_count = 0;
    uint64_t first_start_time_ps = 0;
    uint64_t last_finish_time_ps = 0;
    bool initialized = false;
    std::map<std::string, std::vector<std::pair<uint64_t, uint64_t>>> service_intervals;
};

uint64_t saturated_add(uint64_t lhs, uint64_t rhs) noexcept {
    if (rhs > std::numeric_limits<uint64_t>::max() - lhs) {
        return std::numeric_limits<uint64_t>::max();
    }
    return lhs + rhs;
}

uint64_t occupied_time(std::vector<std::pair<uint64_t, uint64_t>> intervals) {
    intervals.erase(
        std::remove_if(intervals.begin(), intervals.end(), [](const auto& interval) {
            return interval.second <= interval.first;
        }),
        intervals.end());
    return occupied_interval_time(std::move(intervals));
}

struct ServiceIntervalExtraction {
    bool has_service_events = false;
    bool complete = true;
    std::map<std::string, std::vector<std::pair<uint64_t, uint64_t>>> intervals;
};

ServiceIntervalExtraction extract_service_intervals(const Fabric::ExecutionRecord& record) {
    ServiceIntervalExtraction extraction;
    std::map<std::string, std::deque<uint64_t>> pending_starts;
    std::vector<size_t> event_order(record.execution_events.size());
    for (size_t index = 0; index < event_order.size(); ++index) {
        event_order[index] = index;
    }
    std::stable_sort(event_order.begin(), event_order.end(), [&](size_t lhs, size_t rhs) {
        return record.execution_events[lhs].time_ps < record.execution_events[rhs].time_ps;
    });

    for (const size_t index : event_order) {
        const auto& event = record.execution_events[index];
        if (event.kind != Fabric::FabricEventKind::ServiceStart &&
            event.kind != Fabric::FabricEventKind::ServiceComplete) {
            continue;
        }
        extraction.has_service_events = true;
        if (event.link_id.empty()) {
            extraction.complete = false;
            continue;
        }
        const auto shared = record.resource_annotations.find("shared_resource_id");
        const std::string resource_id = record.module_id + "\tlink\t" +
            (shared == record.resource_annotations.end() ? event.link_id : shared->second);
        const std::string attempt_id = resource_id + "\tattempt\t" +
                                       std::to_string(event.attempt);
        extraction.intervals.try_emplace(resource_id);
        if (event.kind == Fabric::FabricEventKind::ServiceStart) {
            pending_starts[attempt_id].push_back(event.time_ps);
            continue;
        }
        auto pending = pending_starts.find(attempt_id);
        if (pending == pending_starts.end() || pending->second.empty()) {
            extraction.complete = false;
            continue;
        }
        const uint64_t start_time_ps = pending->second.front();
        pending->second.pop_front();
        if (event.time_ps < start_time_ps) {
            extraction.complete = false;
            continue;
        }
        extraction.intervals[resource_id].emplace_back(start_time_ps, event.time_ps);
    }
    for (const auto& [_, starts] : pending_starts) {
        if (!starts.empty()) {
            extraction.complete = false;
            break;
        }
    }
    return extraction;
}

void add_service_intervals(const Fabric::ExecutionRecord& record,
                           DomainUtilizationAccumulator& accumulator) {
    ServiceIntervalExtraction extraction = extract_service_intervals(record);
    if (extraction.has_service_events && extraction.complete) {
        for (auto& [resource_id, intervals] : extraction.intervals) {
            auto& destination = accumulator.service_intervals[resource_id];
            destination.insert(destination.end(), intervals.begin(), intervals.end());
        }
        return;
    }

    const uint64_t elapsed_time_ps = record.finish_time_ps >= record.start_time_ps
                                         ? record.finish_time_ps - record.start_time_ps
                                         : 0;
    const uint64_t busy_time_ps = std::min(effective_fabric_busy_time_ps(record),
                                           elapsed_time_ps);
    const std::string resource_id = record.module_id.empty()
                                        ? "domain_default_service_resource"
                                        : "module\t" + record.module_id;
    accumulator.service_intervals.try_emplace(resource_id);
    if (busy_time_ps > 0) {
        accumulator.service_intervals[resource_id].emplace_back(
            record.finish_time_ps - busy_time_ps, record.finish_time_ps);
    }
}

uint64_t normalized_domain_busy_time(const DomainUtilizationAccumulator& accumulator) {
    if (accumulator.service_intervals.empty()) {
        return 0;
    }
    long double total_resource_busy_time_ps = 0.0L;
    for (const auto& [_, intervals] : accumulator.service_intervals) {
        total_resource_busy_time_ps += static_cast<long double>(occupied_time(intervals));
    }
    const long double normalized_busy_time_ps =
        total_resource_busy_time_ps /
        static_cast<long double>(accumulator.service_intervals.size());
    const long double maximum =
        static_cast<long double>(std::numeric_limits<uint64_t>::max());
    if (normalized_busy_time_ps >= maximum) {
        return std::numeric_limits<uint64_t>::max();
    }
    return static_cast<uint64_t>(normalized_busy_time_ps);
}

struct RequestFabricContributionAccumulator {
    uint64_t record_count = 0;
    uint64_t busy_time_ps = 0;
    double queue_delay_us = 0.0;
    double congestion_delay_us = 0.0;
    double runtime_us = 0.0;
    std::map<std::string, double> domain_delay_us;
    std::map<std::string, double> phase_delay_us;
    std::map<std::string, std::string> phase_collective_ids;
    std::string network_profile;
    std::string network_profile_selection;
    std::string network_profile_asset_id;
    std::string network_profile_claim_scope;
    bool network_profile_lineage_mixed = false;
};

struct PhaseFabricContributionAccumulator {
    std::string request_id;
    std::string collective_id;
    std::string phase_id;
    std::string domain_id;
    uint64_t record_count = 0;
    uint64_t busy_time_ps = 0;
    double queue_delay_us = 0.0;
    double congestion_delay_us = 0.0;
    double runtime_us = 0.0;
    std::string memory_event_id;
    std::string memory_operation;
    std::string memory_match_status;
    double memory_latency_us = 0.0;
    std::string device_task_id;
    std::string device_profile;
    std::string device_profile_selection;
    std::string device_profile_asset_id;
    std::string device_profile_claim_scope;
    bool device_profile_lineage_mixed = false;
    std::string device_stream_id;
    std::string device_match_status;
    std::string network_profile;
    std::string network_profile_selection;
    std::string network_profile_asset_id;
    std::string network_profile_claim_scope;
    double device_latency_us = 0.0;
    double device_occupancy_ratio = 0.0;
    double device_contention_delay_us = 0.0;
    std::string resource_convergence_status;
    std::string transfer_kind;
    bool not_s5_collective = false;
    std::string pd_handoff_id;
    std::string pd_disaggregation_group_id;
    std::string pd_source_placement_group_id;
    std::string pd_destination_placement_group_id;
};

std::string annotation_value_or_empty(const std::map<std::string, std::string>& annotations,
                                      const std::string& key) {
    auto it = annotations.find(key);
    return it == annotations.end() ? "" : it->second;
}

std::vector<std::string> batch_request_ids_or_empty(
    const std::map<std::string, std::string>& annotations) {
    const auto encoded = annotation_value_or_empty(annotations, "batch_request_ids");
    if (encoded.empty())
        return {};
    try {
        const auto parsed = JsonParser(encoded).parse();
        if (!parsed.is_array())
            return {};
        std::vector<std::string> ids;
        std::set<std::string> seen;
        for (const auto& value : parsed.as_array()) {
            if (value.is_string() && !value.as_string().empty() &&
                seen.insert(value.as_string()).second)
                ids.push_back(value.as_string());
        }
        return ids;
    } catch (const std::exception&) {
        return {};
    }
}

void accumulate_request_network_lineage(RequestFabricContributionAccumulator& accumulator,
                                        const Fabric::ExecutionRecord& record) {
    const auto profile =
        annotation_value_or_empty(record.resource_annotations, "network_profile_id");
    const auto selection =
        annotation_value_or_empty(record.resource_annotations, "network_profile_selection");
    const auto asset =
        annotation_value_or_empty(record.resource_annotations, "network_profile_asset_id");
    const auto claim_scope =
        annotation_value_or_empty(record.resource_annotations, "network_profile_claim_scope");
    if (profile.empty() && selection.empty() && asset.empty() && claim_scope.empty()) {
        return;
    }
    if (accumulator.network_profile.empty() && !accumulator.network_profile_lineage_mixed) {
        accumulator.network_profile = profile;
        accumulator.network_profile_selection = selection;
        accumulator.network_profile_asset_id = asset;
        accumulator.network_profile_claim_scope = claim_scope;
        return;
    }
    if (accumulator.network_profile_lineage_mixed || accumulator.network_profile != profile ||
        accumulator.network_profile_selection != selection ||
        accumulator.network_profile_asset_id != asset ||
        accumulator.network_profile_claim_scope != claim_scope) {
        accumulator.network_profile_lineage_mixed = true;
        accumulator.network_profile = "mixed";
        accumulator.network_profile_selection = "mixed";
        accumulator.network_profile_asset_id = "mixed";
        accumulator.network_profile_claim_scope = "mixed";
    }
}

void accumulate_device_profile_lineage(PhaseFabricContributionAccumulator &accumulator,
                                       const Fabric::ExecutionRecord &record) {
    const auto profile =
        annotation_value_or_empty(record.resource_annotations, "s4_device_profile");
    const auto selection =
        annotation_value_or_empty(record.resource_annotations, "s4_device_profile_selection");
    const auto asset =
        annotation_value_or_empty(record.resource_annotations, "s4_device_profile_asset_id");
    const auto claim_scope =
        annotation_value_or_empty(record.resource_annotations, "s4_device_profile_claim_scope");
    if (profile == "not_applicable" && selection.empty() && asset.empty() && claim_scope.empty())
        return;
    if (profile.empty() && selection.empty() && asset.empty() && claim_scope.empty())
        return;
    if (accumulator.device_profile.empty() && !accumulator.device_profile_lineage_mixed) {
        accumulator.device_profile = profile;
        accumulator.device_profile_selection = selection;
        accumulator.device_profile_asset_id = asset;
        accumulator.device_profile_claim_scope = claim_scope;
        return;
    }
    if (accumulator.device_profile_lineage_mixed || accumulator.device_profile != profile ||
        accumulator.device_profile_selection != selection ||
        accumulator.device_profile_asset_id != asset ||
        accumulator.device_profile_claim_scope != claim_scope) {
        accumulator.device_profile_lineage_mixed = true;
        accumulator.device_profile = "mixed";
        accumulator.device_profile_selection = "mixed";
        accumulator.device_profile_asset_id = "mixed";
        accumulator.device_profile_claim_scope = "mixed";
    }
}

double annotation_double_or_zero(const std::map<std::string, std::string>& annotations,
                                 const std::string& key) {
    auto it = annotations.find(key);
    if (it == annotations.end() || it->second.empty()) {
        return 0.0;
    }
    try {
        return std::stod(it->second);
    } catch (const std::exception&) {
        return 0.0;
    }
}

} // namespace

SystemMetricsInput layer_detail::build_system_metrics_input_for_host(
    const Fabric::SimulationReport &report,
    const std::map<std::string, S1RuntimeRequestSummary> &runtime_request_summaries,
    bool include_request_attribution) {
    SystemMetricsInput input;
    input.has_fabric_timeline = !report.timeline.empty();
    input.fabric_record_count = static_cast<uint64_t>(report.timeline.size());
    if (report.timeline.empty()) {
        return input;
    }

    uint64_t first_start_time_ps = std::numeric_limits<uint64_t>::max();
    uint64_t last_finish_time_ps = 0;
    std::map<std::string, DomainUtilizationAccumulator> domain_accumulators;
    std::map<std::string, RequestFabricContributionAccumulator> request_accumulators;
    std::map<std::string, PhaseFabricContributionAccumulator> phase_accumulators;
    std::map<std::string, std::string> pd_handoff_request_ids;
    for (const auto &[request_id, summary] : runtime_request_summaries) {
        if (!summary.kv_handoff_id.empty()) {
            pd_handoff_request_ids.emplace(summary.kv_handoff_id, request_id);
        }
    }

    for (const auto& record : report.timeline) {
        if (record.start_time_ps < first_start_time_ps) {
            first_start_time_ps = record.start_time_ps;
        }
        if (record.finish_time_ps > last_finish_time_ps) {
            last_finish_time_ps = record.finish_time_ps;
        }

        const double record_queue_delay_us = static_cast<double>(record.queue_delay_ps) / 1e6;
        const double record_congestion_delay_us = static_cast<double>(record.congestion_delay_ps) / 1e6;
        if (record_queue_delay_us > 0.0 || record_congestion_delay_us > 0.0) {
            input.has_fabric_backpressure_signal = true;
            input.fabric_backpressure_event_count += 1;
            const bool queue_dominates = record_queue_delay_us >= record_congestion_delay_us;
            const double dominant_delay_us = queue_dominates ? record_queue_delay_us : record_congestion_delay_us;
            if (dominant_delay_us >= input.max_fabric_backpressure_delay_us) {
                input.max_fabric_backpressure_delay_us = dominant_delay_us;
                input.dominant_fabric_backpressure_domain_id = record.domain_id;
                input.dominant_fabric_backpressure_kind = queue_dominates ? "queue_delay" : "congestion_delay";
            }
        }

        auto& accumulator = domain_accumulators[record.domain_id];
        accumulator.record_count += 1;
        add_service_intervals(record, accumulator);
        if (!accumulator.initialized) {
            accumulator.first_start_time_ps = record.start_time_ps;
            accumulator.last_finish_time_ps = record.finish_time_ps;
            accumulator.initialized = true;
        } else {
            if (record.start_time_ps < accumulator.first_start_time_ps) {
                accumulator.first_start_time_ps = record.start_time_ps;
            }
            if (record.finish_time_ps > accumulator.last_finish_time_ps) {
                accumulator.last_finish_time_ps = record.finish_time_ps;
            }
        }

        if (!include_request_attribution)
            continue;
        const uint64_t busy_time_ps = effective_fabric_busy_time_ps(record);
        const auto resolve_request_id = [&](const std::string& raw_request_id) {
            std::string request_id = normalize_fabric_request_id(raw_request_id);
            const std::string handoff_id =
                annotation_value_or_empty(record.resource_annotations, "pd_handoff_id");
            const auto pd_request = pd_handoff_request_ids.find(handoff_id);
            if (!handoff_id.empty() && pd_request != pd_handoff_request_ids.end()) {
                request_id = pd_request->second;
            }
            return request_id;
        };
        std::vector<std::string> interval_request_ids;
        if (!record.request_id.empty()) {
            interval_request_ids.push_back(resolve_request_id(record.request_id));
        } else {
            for (const auto& request_id : batch_request_ids_or_empty(record.resource_annotations))
                interval_request_ids.push_back(resolve_request_id(request_id));
        }
        const std::string source_module =
            annotation_value_or_empty(record.resource_annotations, "source_module");
        const std::string transfer_kind =
            annotation_value_or_empty(record.resource_annotations, "transfer_kind");
        const bool cache_transfer = source_module == "kv_cache" ||
                                    transfer_kind == "pd_kv_handoff" ||
                                    transfer_kind == "kv_handoff";
        const bool collective_interval =
            !record.collective_id.empty() &&
            annotation_value_or_empty(record.resource_annotations, "not_s5_collective") !=
                "true" &&
            !cache_transfer;
        const auto append_wait_interval = [&](uint64_t start_time_ps, uint64_t end_time_ps) {
            if (end_time_ps <= start_time_ps)
                return;
            for (const auto& request_id : interval_request_ids)
                input.request_network_wait_intervals.push_back(
                    {request_id, start_time_ps, end_time_ps, collective_interval});
        };
        // Explicit event timestamps govern dynamic waits independently of
        // whether the backend includes scalar queue delay in elapsed time.
        const auto explicit_queue_intervals = layer_detail::explicit_queue_wait_intervals(record);
        if (!explicit_queue_intervals.empty()) {
            for (const auto& interval : explicit_queue_intervals)
                append_wait_interval(interval.first, interval.second);
        }
        if (!record.elapsed_time_includes_queue_delay && record.queue_delay_ps > 0) {
            const uint64_t queue_start =
                record.start_time_ps >= record.queue_delay_ps
                    ? record.start_time_ps - record.queue_delay_ps
                    : record.release_time_ps;
            append_wait_interval(queue_start, record.start_time_ps);
        }
        // The dense host also activates pressure for congestion without queueing.
        // Use the same bounded aggregate interval as its feedback callbacks;
        // Explicit credit-wait events remain authoritative. Summing delay
        // scalars would double-count concurrent transfers.
        if (record.fidelity_level == "des" && explicit_queue_intervals.empty() &&
            record.congestion_delay_ps > 0 &&
            record.finish_time_ps > record.start_time_ps) {
            const uint64_t duration = record.finish_time_ps - record.start_time_ps;
            append_wait_interval(
                record.start_time_ps,
                record.start_time_ps + std::min(record.congestion_delay_ps, duration));
        }
        for (const auto& request_id : interval_request_ids) {
            if (request_id.empty())
                continue;
            std::string contribution_phase_id = record.phase_id;
            if (contribution_phase_id.empty()) {
                contribution_phase_id = "fabric_phase::" + record.collective_id + "::" +
                                        record.domain_id;
            }
            if (record.request_id.empty() && interval_request_ids.size() > 1)
                contribution_phase_id += "::request::" + request_id;
            auto& request_accumulator = request_accumulators[request_id];
            const double queue_delay_us = static_cast<double>(record.queue_delay_ps) / 1e6;
            const double congestion_delay_us = static_cast<double>(record.congestion_delay_ps) / 1e6;
            const uint64_t runtime_ps = effective_fabric_runtime_ps(record);
            request_accumulator.record_count += 1;
            request_accumulator.busy_time_ps += busy_time_ps;
            request_accumulator.queue_delay_us += queue_delay_us;
            request_accumulator.congestion_delay_us += congestion_delay_us;
            request_accumulator.runtime_us += static_cast<double>(runtime_ps) / 1e6;
            request_accumulator.domain_delay_us[record.domain_id] += queue_delay_us + congestion_delay_us;
            request_accumulator.phase_delay_us[contribution_phase_id] +=
                queue_delay_us + congestion_delay_us;
            request_accumulator.phase_collective_ids[contribution_phase_id] =
                record.collective_id;
            accumulate_request_network_lineage(request_accumulator, record);

            std::string phase_key;
            phase_key.reserve(request_id.size() + contribution_phase_id.size() +
                              record.domain_id.size() + 2);
            phase_key = request_id;
            phase_key += '\t';
            phase_key += contribution_phase_id;
            phase_key += '\t';
            phase_key += record.domain_id;
            auto& phase_accumulator = phase_accumulators[phase_key];
            phase_accumulator.request_id = request_id;
            phase_accumulator.collective_id = record.collective_id;
            phase_accumulator.phase_id = contribution_phase_id;
            phase_accumulator.domain_id = record.domain_id;
            phase_accumulator.record_count += 1;
            phase_accumulator.busy_time_ps += busy_time_ps;
            phase_accumulator.queue_delay_us += queue_delay_us;
            phase_accumulator.congestion_delay_us += congestion_delay_us;
            phase_accumulator.runtime_us += static_cast<double>(runtime_ps) / 1e6;
            if (phase_accumulator.memory_event_id.empty()) {
                phase_accumulator.memory_event_id =
                    annotation_value_or_empty(record.resource_annotations, "s3_event_id");
                phase_accumulator.memory_operation =
                    annotation_value_or_empty(record.resource_annotations, "s3_operation");
                phase_accumulator.memory_match_status =
                    annotation_value_or_empty(record.resource_annotations, "s3_match_status");
            }
            if (phase_accumulator.device_task_id.empty()) {
                phase_accumulator.device_task_id =
                    annotation_value_or_empty(record.resource_annotations, "s4_task_id");
                phase_accumulator.device_stream_id =
                    annotation_value_or_empty(record.resource_annotations, "s4_stream_id");
                phase_accumulator.device_match_status =
                    annotation_value_or_empty(record.resource_annotations, "s4_match_status");
            }
            accumulate_device_profile_lineage(phase_accumulator, record);
            if (phase_accumulator.network_profile.empty()) {
                phase_accumulator.network_profile =
                    annotation_value_or_empty(record.resource_annotations, "network_profile_id");
                phase_accumulator.network_profile_selection =
                    annotation_value_or_empty(record.resource_annotations, "network_profile_selection");
                phase_accumulator.network_profile_asset_id =
                    annotation_value_or_empty(record.resource_annotations, "network_profile_asset_id");
                phase_accumulator.network_profile_claim_scope =
                    annotation_value_or_empty(record.resource_annotations, "network_profile_claim_scope");
            }
            if (phase_accumulator.resource_convergence_status.empty()) {
                phase_accumulator.resource_convergence_status =
                    annotation_value_or_empty(record.resource_annotations, "resource_convergence_status");
            }
            if (phase_accumulator.transfer_kind.empty()) {
                phase_accumulator.transfer_kind =
                    annotation_value_or_empty(record.resource_annotations, "transfer_kind");
                phase_accumulator.not_s5_collective =
                    annotation_value_or_empty(record.resource_annotations, "not_s5_collective") == "true";
                phase_accumulator.pd_handoff_id =
                    annotation_value_or_empty(record.resource_annotations, "pd_handoff_id");
                phase_accumulator.pd_disaggregation_group_id =
                    annotation_value_or_empty(record.resource_annotations, "pd_disaggregation_group_id");
                phase_accumulator.pd_source_placement_group_id =
                    annotation_value_or_empty(record.resource_annotations, "pd_source_placement_group_id");
                phase_accumulator.pd_destination_placement_group_id =
                    annotation_value_or_empty(record.resource_annotations, "pd_destination_placement_group_id");
            }
            phase_accumulator.memory_latency_us +=
                annotation_double_or_zero(record.resource_annotations, "s3_estimated_latency_us");
            phase_accumulator.device_latency_us +=
                annotation_double_or_zero(record.resource_annotations, "s4_estimated_latency_us");
            phase_accumulator.device_occupancy_ratio = std::max(
                phase_accumulator.device_occupancy_ratio,
                annotation_double_or_zero(record.resource_annotations, "s4_occupancy_ratio"));
            phase_accumulator.device_contention_delay_us +=
                annotation_double_or_zero(record.resource_annotations, "s4_contention_delay_us");
        }
    }

    input.active_fabric_domain_count = static_cast<uint64_t>(domain_accumulators.size());
    input.fabric_observation_window_ps =
        last_finish_time_ps >= first_start_time_ps ? last_finish_time_ps - first_start_time_ps : 0;
    for (const auto& [domain_id, accumulator] : domain_accumulators) {
        FabricDomainUtilizationRecord record;
        record.domain_id = domain_id;
        record.record_count = accumulator.record_count;
        record.busy_time_ps = normalized_domain_busy_time(accumulator);
        input.fabric_busy_time_ps = saturated_add(input.fabric_busy_time_ps,
                                                  record.busy_time_ps);
        record.observation_window_ps =
            accumulator.last_finish_time_ps >= accumulator.first_start_time_ps
                ? accumulator.last_finish_time_ps - accumulator.first_start_time_ps
                : 0;
        if (record.observation_window_ps > 0) {
            record.utilization_ratio =
                static_cast<double>(record.busy_time_ps) /
                static_cast<double>(record.observation_window_ps);
        }
        auto stats_it = report.module_stats.find(domain_id);
        if (stats_it != report.module_stats.end()) {
            record.queue_delay_us = stats_it->second.total_queue_delay_us;
            record.congestion_delay_us = stats_it->second.total_congestion_delay_us;
            record.runtime_us = stats_it->second.total_runtime_us;
            if (record.runtime_us > 0.0) {
                record.queue_delay_ratio = record.queue_delay_us / record.runtime_us;
                record.congestion_delay_ratio = record.congestion_delay_us / record.runtime_us;
            }
        }
        input.fabric_domain_utilization.push_back(record);
    }
    if (input.fabric_observation_window_ps > 0 &&
        input.active_fabric_domain_count > 0) {
        const long double denominator_ps =
            static_cast<long double>(input.fabric_observation_window_ps) *
            static_cast<long double>(input.active_fabric_domain_count);
        long double normalized_busy_time_ps = 0.0L;
        for (const auto& record : input.fabric_domain_utilization) {
            normalized_busy_time_ps += static_cast<long double>(record.busy_time_ps);
        }
        input.fabric_utilization_ratio =
            static_cast<double>(normalized_busy_time_ps / denominator_ps);
    }
    for (const auto& [request_id, accumulator] : request_accumulators) {
        FabricRequestContributionRecord record;
        record.request_id = request_id;
        record.record_count = accumulator.record_count;
        record.busy_time_ps = accumulator.busy_time_ps;
        record.queue_delay_us = accumulator.queue_delay_us;
        record.congestion_delay_us = accumulator.congestion_delay_us;
        record.runtime_us = accumulator.runtime_us;
        if (record.runtime_us > 0.0) {
            record.queue_delay_ratio = record.queue_delay_us / record.runtime_us;
            record.congestion_delay_ratio = record.congestion_delay_us / record.runtime_us;
        }
        auto dominant_domain =
            std::max_element(accumulator.domain_delay_us.begin(),
                             accumulator.domain_delay_us.end(),
                             [](const auto& lhs, const auto& rhs) {
                                 return lhs.second < rhs.second;
                             });
        if (dominant_domain != accumulator.domain_delay_us.end()) {
            record.dominant_domain_id = dominant_domain->first;
        }
        auto dominant_phase =
            std::max_element(accumulator.phase_delay_us.begin(),
                             accumulator.phase_delay_us.end(),
                             [](const auto& lhs, const auto& rhs) {
                                 return lhs.second < rhs.second;
                             });
        if (dominant_phase != accumulator.phase_delay_us.end()) {
            record.dominant_phase_id = dominant_phase->first;
            auto collective_it = accumulator.phase_collective_ids.find(dominant_phase->first);
            if (collective_it != accumulator.phase_collective_ids.end()) {
                record.dominant_collective_id = collective_it->second;
            }
        }
        if (record.queue_delay_us == 0.0 && record.congestion_delay_us == 0.0) {
            record.dominant_delay_kind = "none";
        } else {
            record.dominant_delay_kind =
                record.queue_delay_us >= record.congestion_delay_us ? "queue_delay" : "congestion_delay";
        }
        record.network_profile = accumulator.network_profile;
        record.network_profile_selection = accumulator.network_profile_selection;
        record.network_profile_asset_id = accumulator.network_profile_asset_id;
        record.network_profile_claim_scope = accumulator.network_profile_claim_scope;
        input.request_fabric_contributions.push_back(record);
    }
    for (const auto& [_, accumulator] : phase_accumulators) {
        FabricPhaseContributionRecord record;
        record.request_id = accumulator.request_id;
        record.collective_id = accumulator.collective_id;
        record.phase_id = accumulator.phase_id;
        record.domain_id = accumulator.domain_id;
        record.record_count = accumulator.record_count;
        record.busy_time_ps = accumulator.busy_time_ps;
        record.queue_delay_us = accumulator.queue_delay_us;
        record.congestion_delay_us = accumulator.congestion_delay_us;
        record.runtime_us = accumulator.runtime_us;
        record.memory_event_id = accumulator.memory_event_id;
        record.memory_operation = accumulator.memory_operation;
        record.memory_match_status = accumulator.memory_match_status;
        record.memory_latency_us = accumulator.memory_latency_us;
        record.device_task_id = accumulator.device_task_id;
        record.device_profile = accumulator.device_profile;
        record.device_profile_selection = accumulator.device_profile_selection;
        record.device_profile_asset_id = accumulator.device_profile_asset_id;
        record.device_profile_claim_scope = accumulator.device_profile_claim_scope;
        record.device_stream_id = accumulator.device_stream_id;
        record.device_match_status = accumulator.device_match_status;
        record.network_profile = accumulator.network_profile;
        record.network_profile_selection = accumulator.network_profile_selection;
        record.network_profile_asset_id = accumulator.network_profile_asset_id;
        record.network_profile_claim_scope = accumulator.network_profile_claim_scope;
        record.device_latency_us = accumulator.device_latency_us;
        record.device_occupancy_ratio = accumulator.device_occupancy_ratio;
        record.device_contention_delay_us = accumulator.device_contention_delay_us;
        record.resource_convergence_status = accumulator.resource_convergence_status;
        record.transfer_kind = accumulator.transfer_kind;
        record.not_s5_collective = accumulator.not_s5_collective;
        record.pd_handoff_id = accumulator.pd_handoff_id;
        record.pd_disaggregation_group_id = accumulator.pd_disaggregation_group_id;
        record.pd_source_placement_group_id = accumulator.pd_source_placement_group_id;
        record.pd_destination_placement_group_id = accumulator.pd_destination_placement_group_id;
        if (record.runtime_us > 0.0) {
            record.queue_delay_ratio = record.queue_delay_us / record.runtime_us;
            record.congestion_delay_ratio = record.congestion_delay_us / record.runtime_us;
        }
        if (record.queue_delay_us == 0.0 && record.congestion_delay_us == 0.0) {
            record.dominant_delay_kind = "none";
        } else {
            record.dominant_delay_kind =
                record.queue_delay_us >= record.congestion_delay_us ? "queue_delay" : "congestion_delay";
        }
        input.phase_fabric_contributions.push_back(record);
    }
    return input;
}

SystemMetricsInput build_system_metrics_input(
    const Fabric::SimulationReport& report,
    const std::map<std::string, S1RuntimeRequestSummary>& runtime_request_summaries) {
    return layer_detail::build_system_metrics_input_for_host(report, runtime_request_summaries, true);
}

void attach_device_metrics(SystemMetricsInput& metrics, const Fabric::TopologySpec& topology,
                           const std::vector<ResourceOperationRecord>& operations,
                           uint64_t observation_start_time_ps,
                           uint64_t observation_end_time_ps) {
    if (observation_end_time_ps < observation_start_time_ps)
        throw std::invalid_argument("DEVICE_METRICS_OBSERVATION_WINDOW_INVALID");
    metrics.device_metrics.clear();
    metrics.representative_device_task_count = 0;
    metrics.unmapped_device_task_count = 0;
    std::map<std::string, size_t> index_by_device;
    const uint64_t window_ps = observation_end_time_ps - observation_start_time_ps;
    for (const auto& device : topology.devices) {
        if (!index_by_device.emplace(device.device_id, metrics.device_metrics.size()).second)
            throw std::invalid_argument("DEVICE_METRICS_TOPOLOGY_ID_DUPLICATED");
        SystemMetricsInput::DeviceMetricsRecord record;
        record.device_id = device.device_id;
        record.device_type = device.device_type;
        record.group_id = device.group_id;
        record.observation_window_ps = window_ps;
        metrics.device_metrics.push_back(std::move(record));
    }

    // The resource report also contains submission transitions. Select one committed
    // completion per operation identity before attributing any device activity.
    std::map<std::string, const ResourceOperationRecord*> completed;
    for (const auto& operation : operations) {
        if (operation.contract.resource_kind == "device" && operation.state == "completed")
            completed[operation.contract.operation_id] = &operation;
    }
    std::vector<std::vector<std::pair<uint64_t, uint64_t>>> intervals(metrics.device_metrics.size());
    bool unlocated_representative = false;
    const auto split_value = [](const uint64_t value, const size_t index, const size_t count) {
        if (count == 0)
            return uint64_t{0};
        const uint64_t quotient = value / count;
        const uint64_t remainder = value % count;
        return quotient + (index < remainder ? 1U : 0U);
    };
    for (const auto& [id, operation] : completed) {
        (void)id;
        if (operation->completion_time_ps < operation->start_time_ps)
            throw std::invalid_argument("DEVICE_METRICS_OPERATION_INTERVAL_INVALID");
        const auto scope = operation->attributes.find("device_scope");
        if (scope != operation->attributes.end() &&
            scope->second == "homogeneous_tp_rank_representative") {
            ++metrics.representative_device_task_count;
            std::vector<std::string> placements;
            const auto placements_it = operation->attributes.find("placement_ids");
            if (placements_it != operation->attributes.end()) {
                std::stringstream stream(placements_it->second);
                std::string placement;
                while (std::getline(stream, placement, ',')) {
                    if (!placement.empty() &&
                        std::find(placements.begin(), placements.end(), placement) == placements.end())
                        placements.push_back(placement);
                }
            }
            std::vector<size_t> mapped_positions;
            for (const auto& placement : placements) {
                const auto position = index_by_device.find(placement);
                if (position != index_by_device.end())
                    mapped_positions.push_back(position->second);
            }
            if (!mapped_positions.empty()) {
                const auto phase = operation->attributes.find("execution_phase");
                const uint64_t service_time = operation->attributes.count("kernel_service_attribution_ps")
                                                  ? std::stoull(operation->attributes.at("kernel_service_attribution_ps"))
                                                  : operation->completion_time_ps - operation->start_time_ps;
                const uint64_t begin = std::max(observation_start_time_ps, operation->start_time_ps);
                const uint64_t end = std::min(observation_end_time_ps, operation->completion_time_ps);
                for (size_t index = 0; index < mapped_positions.size(); ++index) {
                    auto& record = metrics.device_metrics[mapped_positions[index]];
                    record.evidence_state = "modeled_device_tasks";
                    ++record.task_count;
                    if (phase != operation->attributes.end()) {
                        record.prefill_task_count += phase->second == "prefill";
                        record.decode_task_count += phase->second == "decode";
                    }
                    record.modeled_memory_bytes = saturated_add(
                        record.modeled_memory_bytes,
                        split_value(operation->contract.bytes, index, mapped_positions.size()));
                    record.service_time_ps = saturated_add(
                        record.service_time_ps,
                        split_value(service_time, index, mapped_positions.size()));
                    if (end > begin)
                        intervals[mapped_positions[index]].emplace_back(begin, end);
                }
                continue;
            }
            const auto representative_placement = operation->attributes.find("placement_id");
            if (representative_placement != operation->attributes.end()) {
                const auto representative = index_by_device.find(representative_placement->second);
                if (representative != index_by_device.end() &&
                    metrics.device_metrics[representative->second].task_count == 0)
                    metrics.device_metrics[representative->second].evidence_state =
                        "representative_only";
                else if (representative == index_by_device.end())
                    unlocated_representative = true;
            } else {
                unlocated_representative = true;
            }
            continue;
        }
        const auto placement = operation->attributes.find("placement_id");
        const auto position = placement == operation->attributes.end()
                                  ? index_by_device.end()
                                  : index_by_device.find(placement->second);
        if (position == index_by_device.end()) {
            ++metrics.unmapped_device_task_count;
            continue;
        }
        auto& record = metrics.device_metrics[position->second];
        record.evidence_state = "modeled_device_tasks";
        ++record.task_count;
        const auto phase = operation->attributes.find("execution_phase");
        if (phase != operation->attributes.end()) {
            record.prefill_task_count += phase->second == "prefill";
            record.decode_task_count += phase->second == "decode";
        }
        record.modeled_memory_bytes = saturated_add(record.modeled_memory_bytes,
                                                    operation->contract.bytes);
        record.service_time_ps = saturated_add(
            record.service_time_ps,
            operation->attributes.count("kernel_service_attribution_ps")
                ? std::stoull(operation->attributes.at("kernel_service_attribution_ps"))
                : operation->completion_time_ps - operation->start_time_ps);
        const uint64_t begin = std::max(observation_start_time_ps, operation->start_time_ps);
        const uint64_t end = std::min(observation_end_time_ps, operation->completion_time_ps);
        if (end > begin)
            intervals[position->second].emplace_back(begin, end);
    }
    for (size_t index = 0; index < metrics.device_metrics.size(); ++index) {
        auto& record = metrics.device_metrics[index];
        record.active_time_ps = occupied_time(std::move(intervals[index]));
        if (window_ps > 0)
            record.active_time_ratio = static_cast<double>(
                static_cast<long double>(record.active_time_ps) / window_ps);
        if (record.task_count == 0 && unlocated_representative)
            record.evidence_state = "representative_only";
    }
}

} // namespace TileSim::Core
