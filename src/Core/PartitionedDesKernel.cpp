#include "Core/PartitionedDesKernel.h"

#include "Core/PartitionedDesCheckpointArchive.h"
#include "Core/TextSupport.h"

#include <algorithm>
#include <exception>
#include <future>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <utility>

namespace TileSim {
namespace Core {
namespace {

ContractResult partition_failure(const std::string &code, const std::string &message,
                                 const std::string &field = {}) {
    return contract_fail_closed(ErrorCategory::ContractViolation, code, message, field);
}

bool explicit_provenance(const TraceProvenance &provenance) {
    if (provenance.source_mode == TraceSourceMode::SyntheticTrace) {
        return provenance.calibration_level == CalibrationLevel::Uncalibrated &&
               (provenance.allowed_claim_scope == AllowedClaimScope::Exploratory ||
                provenance.allowed_claim_scope == AllowedClaimScope::Comparative);
    }
    if (provenance.source_mode == TraceSourceMode::CompatibilityHarnessTrace) {
        return (provenance.calibration_level == CalibrationLevel::Uncalibrated ||
                provenance.calibration_level == CalibrationLevel::PartiallyCalibrated) &&
               (provenance.allowed_claim_scope == AllowedClaimScope::Exploratory ||
                provenance.allowed_claim_scope == AllowedClaimScope::Comparative);
    }
    if (provenance.source_mode != TraceSourceMode::RealTrace) {
        return false;
    }
    if (provenance.calibration_level == CalibrationLevel::Uncalibrated) {
        return provenance.allowed_claim_scope == AllowedClaimScope::Exploratory;
    }
    if (provenance.calibration_level == CalibrationLevel::PartiallyCalibrated) {
        return provenance.allowed_claim_scope == AllowedClaimScope::Comparative;
    }
    if (provenance.calibration_level == CalibrationLevel::Calibrated) {
        return provenance.allowed_claim_scope == AllowedClaimScope::CalibratedPrediction;
    }
    return provenance.calibration_level == CalibrationLevel::HeldOutValidated &&
           provenance.allowed_claim_scope == AllowedClaimScope::HeldOutValidation;
}

uint64_t window_index(const uint64_t time_ps, const uint64_t start_time_ps,
                      const uint64_t window_ps) {
    return (time_ps - start_time_ps) / window_ps;
}

uint64_t window_start(const uint64_t index, const uint64_t start_time_ps,
                      const uint64_t window_ps) {
    if (index > (std::numeric_limits<uint64_t>::max() - start_time_ps) / window_ps) {
        return std::numeric_limits<uint64_t>::max();
    }
    return start_time_ps + index * window_ps;
}

uint64_t window_end(const uint64_t start_ps, const uint64_t window_ps) {
    const uint64_t span = window_ps - 1;
    if (span > std::numeric_limits<uint64_t>::max() - start_ps) {
        return std::numeric_limits<uint64_t>::max();
    }
    return start_ps + span;
}

bool same_event(const SimulationEventIngressRecord &lhs, const SimulationEventIngressRecord &rhs) {
    const ContractHeader &lhs_header = lhs.event.header;
    const ContractHeader &rhs_header = rhs.event.header;
    return lhs.boundary == rhs.boundary && lhs.origin == rhs.origin &&
           lhs_header.schema_version == rhs_header.schema_version &&
           lhs_header.contract_kind == rhs_header.contract_kind &&
           lhs_header.object_id == rhs_header.object_id &&
           lhs_header.source_mode == rhs_header.source_mode &&
           lhs_header.gpu_participation_mode == rhs_header.gpu_participation_mode &&
           lhs_header.fidelity_tier == rhs_header.fidelity_tier &&
           lhs_header.evidence_grade == rhs_header.evidence_grade &&
           lhs.event.event_id == rhs.event.event_id &&
           lhs.event.subject_id == rhs.event.subject_id &&
           lhs.event.event_kind == rhs.event.event_kind &&
           lhs.event.event_time_ps == rhs.event.event_time_ps &&
           lhs.event.dependency_event_ids == rhs.event.dependency_event_ids;
}

bool same_event_sequence(const std::vector<SimulationEventIngressRecord> &lhs,
                         const std::vector<SimulationEventIngressRecord> &rhs) {
    return lhs.size() == rhs.size() && std::equal(lhs.begin(), lhs.end(), rhs.begin(), same_event);
}

bool same_pending_events(std::vector<SimulationEventIngressRecord> lhs,
                         std::vector<SimulationEventIngressRecord> rhs) {
    std::sort(lhs.begin(), lhs.end(), deterministic_des_event_less);
    std::sort(rhs.begin(), rhs.end(), deterministic_des_event_less);
    return same_event_sequence(lhs, rhs);
}

bool merge_window_events(const std::vector<SimulationEventIngressRecord> &events,
                         const std::set<std::string> &already_completed,
                         std::vector<SimulationEventIngressRecord> &ordered) {
    std::set<std::string> completed = already_completed;
    std::vector<bool> emitted(events.size(), false);
    ordered.clear();
    ordered.reserve(events.size());
    while (ordered.size() < events.size()) {
        std::vector<size_t> ready;
        for (size_t index = 0; index < events.size(); ++index) {
            if (emitted[index]) {
                continue;
            }
            const auto &dependencies = events[index].event.dependency_event_ids;
            if (std::all_of(dependencies.begin(), dependencies.end(),
                            [&](const std::string &id) { return completed.count(id) != 0; })) {
                ready.push_back(index);
            }
        }
        if (ready.empty()) {
            ordered.clear();
            return false;
        }
        const size_t next =
            *std::min_element(ready.begin(), ready.end(), [&](const size_t lhs, const size_t rhs) {
                return deterministic_des_event_less(events[lhs], events[rhs]);
            });
        emitted[next] = true;
        completed.insert(events[next].event.event_id);
        ordered.push_back(events[next]);
    }
    return true;
}

ContractResult validate_partitioning(const DesRunConfiguration &configuration,
                                     const PartitionedDesConfiguration &partitioning,
                                     std::map<std::string, size_t> &subject_partition) {
    subject_partition.clear();
    if (partitioning.schema_version != kPartitionedDesSchemaVersion ||
        partitioning.synchronization_window_ps == 0 || partitioning.max_stream_records == 0 ||
        partitioning.max_stream_records > kPartitionedDesMaxStreamRecords ||
        partitioning.partitions.size() < 2 ||
        partitioning.partitions.size() > kPartitionedDesMaxPartitions ||
        !explicit_provenance(partitioning.provenance)) {
        return partition_failure(
            "PARTITIONED_DES_CONFIG_INVALID",
            "partitioned DES requires the supported schema, at least two partitions, bounded "
            "synchronization and stream budgets, and explicit Trace provenance");
    }

    std::set<std::string> partition_ids;
    for (size_t index = 0; index < partitioning.partitions.size(); ++index) {
        const DesPartitionSpec &partition = partitioning.partitions[index];
        if (partition.partition_id.empty() || partition.subject_ids.empty() ||
            !partition_ids.insert(partition.partition_id).second) {
            return partition_failure(
                "PARTITIONED_DES_PARTITION_INVALID",
                "partition identities and nonempty subject ownership must be unique",
                partition.partition_id);
        }
        for (const std::string &subject_id : partition.subject_ids) {
            if (subject_id.empty() || !subject_partition.emplace(subject_id, index).second) {
                return partition_failure("PARTITIONED_DES_SUBJECT_OWNERSHIP_INVALID",
                                         "every subject must have exactly one partition owner",
                                         subject_id);
            }
        }
    }
    if (subject_partition.size() > configuration.max_committed_events) {
        return partition_failure("PARTITIONED_DES_SUBJECT_BUDGET_EXCEEDED",
                                 "partition subject ownership must fit the global event budget");
    }
    return contract_success();
}

void summarize(PartitionedDesRunResult &result, const PartitionedDesConfiguration &partitioning,
               const size_t window_count, const size_t total_stream_record_count) {
    result.state_summary.logical_time_ps = result.selected_result.logical_time_ps;
    result.state_summary.partition_count = partitioning.partitions.size();
    result.state_summary.synchronization_window_count = window_count;
    result.state_summary.committed_event_count = result.selected_result.committed_events.size();
    result.state_summary.pending_event_count =
        result.selected_result.checkpoint.pending_events.size();
    result.state_summary.committed_event_digest = result.selected_result.committed_event_digest;
    result.state_summary.provenance = partitioning.provenance;
    result.state_summary.stream_record_count = result.stream_records.size();
    result.state_summary.total_stream_record_count = total_stream_record_count;
    result.state_summary.stream_records_truncated =
        total_stream_record_count > result.stream_records.size();
}

PartitionedDesRunResult failed_result(const ContractResult &failure,
                                      const PartitionedDesConfiguration &partitioning) {
    PartitionedDesRunResult result;
    result.result = failure;
    result.execution_mode = PartitionedDesExecutionMode::Failed;
    result.selected_result.result = failure;
    result.selected_result.termination = DesTermination::ContractFailure;
    result.state_summary.provenance = partitioning.provenance;
    return result;
}

PartitionedDesRunResult fallback_result(const DesRunResult &reference,
                                        const PartitionedDesConfiguration &partitioning,
                                        const std::string &reason,
                                        PartitionedDesDifferential differential = {}) {
    PartitionedDesRunResult result;
    result.result = reference.result;
    result.selected_result = reference;
    result.differential = std::move(differential);
    result.fallback_reason = reason;
    result.execution_mode = reference.result.succeeded()
                                ? PartitionedDesExecutionMode::SingleProcessFallback
                                : PartitionedDesExecutionMode::Failed;
    summarize(result, partitioning, 0, 0);
    return result;
}

} // namespace

bool PartitionedDesRunResult::completed() const noexcept {
    return result.succeeded() && selected_result.completed();
}

PartitionedDesRunResult
PartitionedDesKernel::run(const DesRunConfiguration &configuration,
                          const SimulationEventIngressBatch &initial_events,
                          const PartitionedDesConfiguration &partitioning) const {
    std::map<std::string, size_t> subject_partition;
    const ContractResult partition_validation =
        validate_partitioning(configuration, partitioning, subject_partition);
    if (!partition_validation.succeeded()) {
        return failed_result(partition_validation, partitioning);
    }

    const DesRunResult reference = DeterministicDesKernel().run(configuration, initial_events);
    if (!reference.result.succeeded()) {
        return fallback_result(reference, partitioning, "single_process_reference_failed");
    }

    const auto unsupported = [&](const std::string &code, const std::string &message,
                                 const std::string &field = {}) {
        if (partitioning.fallback_policy == PartitionedDesFallbackPolicy::SingleProcessReference) {
            PartitionedDesDifferential differential;
            differential.mismatch_code = code;
            differential.reference_digest = reference.committed_event_digest;
            return fallback_result(reference, partitioning, code, std::move(differential));
        }
        return failed_result(partition_failure(code, message, field), partitioning);
    };

    std::map<std::string, SimulationEventIngressRecord> events_by_id;
    for (const auto &record : initial_events.records) {
        if (record.event.header.source_mode != partitioning.provenance.source_mode) {
            return failed_result(
                partition_failure("PARTITIONED_DES_PROVENANCE_CONFLICT",
                                  "event source mode must match the partition execution "
                                  "provenance",
                                  record.event.event_id),
                partitioning);
        }
        if (subject_partition.count(record.event.subject_id) == 0) {
            return unsupported("PARTITIONED_DES_SUBJECT_UNOWNED",
                               "every event subject must be assigned to a partition",
                               record.event.subject_id);
        }
        events_by_id.emplace(record.event.event_id, record);
    }
    for (const auto &record : initial_events.records) {
        const size_t record_partition = subject_partition.at(record.event.subject_id);
        for (const std::string &dependency_id : record.event.dependency_event_ids) {
            const auto dependency = events_by_id.find(dependency_id);
            if (dependency == events_by_id.end()) {
                continue;
            }
            const size_t dependency_partition =
                subject_partition.at(dependency->second.event.subject_id);
            if (record_partition == dependency_partition) {
                continue;
            }
            const uint64_t dependency_window =
                window_index(dependency->second.event.event_time_ps, configuration.start_time_ps,
                             partitioning.synchronization_window_ps);
            const uint64_t record_window =
                window_index(record.event.event_time_ps, configuration.start_time_ps,
                             partitioning.synchronization_window_ps);
            if (dependency_window >= record_window) {
                return unsupported(
                    "PARTITIONED_DES_UNSAFE_CROSS_PARTITION_DEPENDENCY",
                    "cross-partition dependencies must cross a completed synchronization "
                    "window",
                    record.event.event_id);
            }
        }
    }

    struct PartitionState {
        DesRunConfiguration configuration;
        DesCheckpoint checkpoint;
    };
    std::vector<PartitionState> states(partitioning.partitions.size());
    for (size_t index = 0; index < states.size(); ++index) {
        states[index].configuration = configuration;
        states[index].configuration.run_id =
            configuration.run_id + "::partition::" + partitioning.partitions[index].partition_id;
        states[index].configuration.configuration_digest =
            configuration.configuration_digest +
            "::partition::" + partitioning.partitions[index].partition_id;
        states[index].checkpoint.run_id = states[index].configuration.run_id;
        states[index].checkpoint.attempt_id = states[index].configuration.attempt_id;
        states[index].checkpoint.configuration_digest =
            states[index].configuration.configuration_digest;
        states[index].checkpoint.logical_time_ps = configuration.start_time_ps;
        for (const std::string &subject_id : partitioning.partitions[index].subject_ids) {
            states[index].checkpoint.subject_versions[subject_id] = 0;
        }
    }
    for (const auto &record : initial_events.records) {
        states[subject_partition.at(record.event.subject_id)].checkpoint.pending_events.push_back(
            record);
    }

    std::vector<SimulationEventIngressRecord> committed_events;
    std::set<std::string> completed_ids;
    size_t synchronization_window_count = 0;
    size_t total_stream_record_count = 0;
    std::vector<PartitionedDesStreamRecord> stream_records;
    size_t same_time_count = 0;
    uint64_t prior_time_ps = std::numeric_limits<uint64_t>::max();

    while (true) {
        const SimulationEventIngressRecord *next_record = nullptr;
        for (const PartitionState &state : states) {
            for (const auto &record : state.checkpoint.pending_events) {
                if (next_record == nullptr || deterministic_des_event_less(record, *next_record)) {
                    next_record = &record;
                }
            }
        }
        if (next_record == nullptr ||
            next_record->event.event_time_ps > configuration.stop_time_ps) {
            break;
        }
        const bool semantic_stop =
            configuration.stop_boundary != StableSimulationBoundary::Unspecified &&
            next_record->boundary != StableSimulationBoundary::Unspecified &&
            static_cast<int>(next_record->boundary) > static_cast<int>(configuration.stop_boundary);
        if (semantic_stop) {
            break;
        }
        const uint64_t earliest_time_ps = next_record->event.event_time_ps;
        const uint64_t index = window_index(earliest_time_ps, configuration.start_time_ps,
                                            partitioning.synchronization_window_ps);
        const uint64_t start_ps = window_start(index, configuration.start_time_ps,
                                               partitioning.synchronization_window_ps);
        const uint64_t end_ps =
            std::min(window_end(start_ps, partitioning.synchronization_window_ps),
                     configuration.stop_time_ps);

        struct PendingRun {
            size_t partition_index = 0;
            size_t prior_committed_count = 0;
            std::vector<SimulationEventIngressRecord> deferred_events;
            std::future<DesRunResult> future;
        };
        std::vector<PendingRun> pending_runs;
        for (size_t partition_index = 0; partition_index < states.size(); ++partition_index) {
            PartitionState &state = states[partition_index];
            const bool active = std::any_of(state.checkpoint.pending_events.begin(),
                                            state.checkpoint.pending_events.end(),
                                            [&](const SimulationEventIngressRecord &record) {
                                                return record.event.event_time_ps <= end_ps;
                                            });
            if (!active) {
                continue;
            }
            state.checkpoint.completed_event_ids.assign(completed_ids.begin(), completed_ids.end());
            DesRunConfiguration local_configuration = state.configuration;
            local_configuration.stop_time_ps = end_ps;
            DesCheckpoint checkpoint = state.checkpoint;
            PendingRun run;
            run.partition_index = partition_index;
            run.prior_committed_count = checkpoint.committed_events.size();
            const auto deferred_begin = std::stable_partition(
                checkpoint.pending_events.begin(), checkpoint.pending_events.end(),
                [&](const SimulationEventIngressRecord &record) {
                    return record.event.event_time_ps <= end_ps;
                });
            run.deferred_events.assign(deferred_begin, checkpoint.pending_events.end());
            checkpoint.pending_events.erase(deferred_begin, checkpoint.pending_events.end());
            try {
                run.future = std::async(std::launch::async, [local_configuration, checkpoint]() {
                    return DeterministicDesKernel().resume(local_configuration, checkpoint);
                });
            } catch (const std::exception &) {
                return unsupported("PARTITIONED_DES_WORKER_LAUNCH_FAILED",
                                   "partition worker could not be launched within host limits",
                                   partitioning.partitions[partition_index].partition_id);
            }
            pending_runs.push_back(std::move(run));
        }

        std::vector<SimulationEventIngressRecord> window_events;
        bool partition_failed = false;
        std::string partition_failure_code;
        for (PendingRun &run : pending_runs) {
            DesRunResult local;
            try {
                local = run.future.get();
            } catch (const std::exception &) {
                partition_failed = true;
                partition_failure_code = "PARTITIONED_DES_WORKER_EXECUTION_FAILED";
                break;
            }
            if (!local.result.succeeded() ||
                (local.termination != DesTermination::Completed &&
                 local.termination != DesTermination::BoundaryReached)) {
                partition_failed = true;
                partition_failure_code = "PARTITIONED_DES_PARTITION_EXECUTION_FAILED";
                break;
            }
            const auto begin =
                local.committed_events.begin() +
                static_cast<std::vector<SimulationEventIngressRecord>::difference_type>(
                    run.prior_committed_count);
            std::vector<SimulationEventIngressRecord> delta(begin, local.committed_events.end());
            window_events.insert(window_events.end(), delta.begin(), delta.end());
            states[run.partition_index].checkpoint = std::move(local.checkpoint);
            states[run.partition_index].checkpoint.pending_events.insert(
                states[run.partition_index].checkpoint.pending_events.end(),
                run.deferred_events.begin(), run.deferred_events.end());
            ++total_stream_record_count;
            if (stream_records.size() < partitioning.max_stream_records) {
                PartitionedDesStreamRecord record;
                record.window_start_ps = start_ps;
                record.window_end_ps = end_ps;
                record.partition_id = partitioning.partitions[run.partition_index].partition_id;
                record.committed_event_count = delta.size();
                record.committed_event_digest =
                    deterministic_des_event_digest(configuration, delta);
                stream_records.push_back(std::move(record));
            }
        }
        if (partition_failed) {
            return unsupported(partition_failure_code,
                               "one partition could not reach the synchronization boundary");
        }

        std::vector<SimulationEventIngressRecord> ordered_window;
        if (!merge_window_events(window_events, completed_ids, ordered_window)) {
            return unsupported("PARTITIONED_DES_WINDOW_COMMIT_INVALID",
                               "partition window events could not be atomically ordered");
        }
        if (ordered_window.size() > configuration.max_committed_events - committed_events.size()) {
            return unsupported("PARTITIONED_DES_EVENT_BUDGET_EXCEEDED",
                               "partitioned execution exceeded the global event budget");
        }
        size_t candidate_same_time_count = same_time_count;
        uint64_t candidate_prior_time_ps = prior_time_ps;
        for (const auto &record : ordered_window) {
            candidate_same_time_count = record.event.event_time_ps == candidate_prior_time_ps
                                            ? candidate_same_time_count + 1
                                            : 1;
            candidate_prior_time_ps = record.event.event_time_ps;
            if (candidate_same_time_count > configuration.max_same_time_commits) {
                return unsupported("PARTITIONED_DES_ZERO_TIME_BUDGET_EXCEEDED",
                                   "partitioned execution exceeded the global same-time budget");
            }
        }
        same_time_count = candidate_same_time_count;
        prior_time_ps = candidate_prior_time_ps;
        for (const auto &record : ordered_window) {
            completed_ids.insert(record.event.event_id);
            committed_events.push_back(record);
        }
        ++synchronization_window_count;
    }

    DesRunResult partitioned_result;
    partitioned_result.result = contract_success();
    partitioned_result.committed_events = committed_events;
    partitioned_result.committed_event_digest =
        deterministic_des_event_digest(configuration, committed_events);
    partitioned_result.logical_time_ps = configuration.start_time_ps;
    if (!committed_events.empty()) {
        partitioned_result.logical_time_ps = committed_events.back().event.event_time_ps;
    }
    partitioned_result.checkpoint.run_id = configuration.run_id;
    partitioned_result.checkpoint.attempt_id = configuration.attempt_id;
    partitioned_result.checkpoint.configuration_digest = configuration.configuration_digest;
    partitioned_result.checkpoint.logical_time_ps = partitioned_result.logical_time_ps;
    partitioned_result.checkpoint.committed_events = committed_events;
    for (const auto &record : committed_events) {
        partitioned_result.checkpoint.completed_event_ids.push_back(record.event.event_id);
        ++partitioned_result.checkpoint.subject_versions[record.event.subject_id];
    }
    for (const PartitionState &state : states) {
        partitioned_result.checkpoint.pending_events.insert(
            partitioned_result.checkpoint.pending_events.end(),
            state.checkpoint.pending_events.begin(), state.checkpoint.pending_events.end());
    }
    std::sort(partitioned_result.checkpoint.pending_events.begin(),
              partitioned_result.checkpoint.pending_events.end(), deterministic_des_event_less);
    partitioned_result.termination = partitioned_result.checkpoint.pending_events.empty()
                                         ? DesTermination::Completed
                                         : DesTermination::BoundaryReached;

    PartitionedDesDifferential differential;
    differential.compared = true;
    differential.partitioned_digest = partitioned_result.committed_event_digest;
    differential.reference_digest = reference.committed_event_digest;
    differential.matched =
        partitioned_result.termination == reference.termination &&
        partitioned_result.logical_time_ps == reference.logical_time_ps &&
        same_event_sequence(partitioned_result.committed_events, reference.committed_events) &&
        same_pending_events(partitioned_result.checkpoint.pending_events,
                            reference.checkpoint.pending_events) &&
        partitioned_result.checkpoint.completed_event_ids ==
            reference.checkpoint.completed_event_ids &&
        partitioned_result.checkpoint.subject_versions == reference.checkpoint.subject_versions;
    if (!differential.matched) {
        differential.mismatch_code = "PARTITIONED_DES_REFERENCE_MISMATCH";
        if (partitioning.fallback_policy == PartitionedDesFallbackPolicy::SingleProcessReference) {
            const std::string mismatch_code = differential.mismatch_code;
            return fallback_result(reference, partitioning, mismatch_code, std::move(differential));
        }
        return failed_result(
            partition_failure(differential.mismatch_code,
                              "partitioned execution differed from the single-process reference"),
            partitioning);
    }

    PartitionedDesRunResult result;
    result.result = contract_success();
    result.execution_mode = PartitionedDesExecutionMode::Partitioned;
    result.selected_result = std::move(partitioned_result);
    result.differential = std::move(differential);
    result.stream_records = std::move(stream_records);
    summarize(result, partitioning, synchronization_window_count, total_stream_record_count);
    return result;
}

PartitionedDesRunResult
PartitionedDesKernel::resume(const DesRunConfiguration &configuration,
                             const DesCheckpoint &checkpoint,
                             const PartitionedDesConfiguration &partitioning) const {
    std::map<std::string, size_t> subject_partition;
    const ContractResult partition_validation =
        validate_partitioning(configuration, partitioning, subject_partition);
    if (!partition_validation.succeeded()) {
        return failed_result(partition_validation, partitioning);
    }

    if (checkpoint.run_id != configuration.run_id ||
        checkpoint.attempt_id != configuration.attempt_id ||
        checkpoint.configuration_digest != configuration.configuration_digest) {
        return failed_result(
            partition_failure("PARTITIONED_DES_CHECKPOINT_MISMATCH",
                              "checkpoint identity must match the frozen run configuration"),
            partitioning);
    }

    const PartitionedDesCheckpointArchiveResult direct_checkpoint_validation =
        make_partitioned_des_checkpoint_archive(configuration, checkpoint, partitioning);
    if (!direct_checkpoint_validation.succeeded()) {
        return failed_result(direct_checkpoint_validation.result, partitioning);
    }

    const DesRunResult reference = DeterministicDesKernel().resume(configuration, checkpoint);
    if (!reference.result.succeeded()) {
        return fallback_result(reference, partitioning, "single_process_reference_failed");
    }
    if (checkpoint.pending_events.empty()) {
        if (partitioning.fallback_policy == PartitionedDesFallbackPolicy::FailClosed) {
            return failed_result(
                partition_failure(
                    "PARTITIONED_DES_CHECKPOINT_ALREADY_COMPLETE",
                    "an already-complete checkpoint cannot execute through partitioned DES "
                    "under the fail-closed fallback policy"),
                partitioning);
        }
        return fallback_result(reference, partitioning,
                               "PARTITIONED_DES_CHECKPOINT_ALREADY_COMPLETE");
    }
    if (checkpoint.committed_events.size() >= configuration.max_committed_events) {
        return failed_result(
            partition_failure("PARTITIONED_DES_CHECKPOINT_EVENT_BUDGET_EXHAUSTED",
                              "checkpoint consumed the complete global event budget"),
            partitioning);
    }

    const std::set<std::string> completed(checkpoint.completed_event_ids.begin(),
                                          checkpoint.completed_event_ids.end());
    std::map<std::string, SimulationEventIngressRecord> original_pending;
    SimulationEventIngressBatch suffix_events;
    suffix_events.records = checkpoint.pending_events;
    for (auto &record : suffix_events.records) {
        original_pending.emplace(record.event.event_id, record);
        auto &dependencies = record.event.dependency_event_ids;
        dependencies.erase(
            std::remove_if(dependencies.begin(), dependencies.end(),
                           [&](const std::string &id) { return completed.count(id) != 0; }),
            dependencies.end());
    }

    DesRunConfiguration suffix_configuration = configuration;
    suffix_configuration.run_id += "::checkpoint_suffix";
    suffix_configuration.configuration_digest += "::checkpoint_suffix";
    suffix_configuration.start_time_ps = checkpoint.logical_time_ps;
    suffix_configuration.max_committed_events =
        configuration.max_committed_events - checkpoint.committed_events.size();
    const PartitionedDesRunResult suffix = run(suffix_configuration, suffix_events, partitioning);
    if (suffix.execution_mode != PartitionedDesExecutionMode::Partitioned) {
        if (partitioning.fallback_policy == PartitionedDesFallbackPolicy::SingleProcessReference) {
            return fallback_result(reference, partitioning,
                                   suffix.fallback_reason.empty()
                                       ? "PARTITIONED_DES_CHECKPOINT_SUFFIX_FAILED"
                                       : suffix.fallback_reason,
                                   suffix.differential);
        }
        return failed_result(
            partition_failure("PARTITIONED_DES_CHECKPOINT_SUFFIX_FAILED",
                              "checkpoint suffix did not complete through partitioned DES"),
            partitioning);
    }

    DesRunResult resumed;
    resumed.result = contract_success();
    resumed.termination = suffix.selected_result.termination;
    resumed.logical_time_ps = suffix.selected_result.logical_time_ps;
    resumed.committed_events = checkpoint.committed_events;
    for (const auto &record : suffix.selected_result.committed_events) {
        const auto original = original_pending.find(record.event.event_id);
        if (original == original_pending.end()) {
            return failed_result(
                partition_failure("PARTITIONED_DES_CHECKPOINT_EVENT_IDENTITY_LOST",
                                  "checkpoint replay produced an event outside the pending set",
                                  record.event.event_id),
                partitioning);
        }
        resumed.committed_events.push_back(original->second);
    }
    resumed.committed_event_digest =
        deterministic_des_event_digest(configuration, resumed.committed_events);
    resumed.checkpoint.run_id = configuration.run_id;
    resumed.checkpoint.attempt_id = configuration.attempt_id;
    resumed.checkpoint.configuration_digest = configuration.configuration_digest;
    resumed.checkpoint.logical_time_ps = resumed.logical_time_ps;
    resumed.checkpoint.committed_events = resumed.committed_events;
    resumed.checkpoint.completed_event_ids = checkpoint.completed_event_ids;
    resumed.checkpoint.subject_versions = checkpoint.subject_versions;
    for (size_t index = checkpoint.committed_events.size(); index < resumed.committed_events.size();
         ++index) {
        const auto &record = resumed.committed_events[index];
        resumed.checkpoint.completed_event_ids.push_back(record.event.event_id);
        ++resumed.checkpoint.subject_versions[record.event.subject_id];
    }
    for (const auto &record : suffix.selected_result.checkpoint.pending_events) {
        const auto original = original_pending.find(record.event.event_id);
        if (original == original_pending.end()) {
            return failed_result(
                partition_failure("PARTITIONED_DES_CHECKPOINT_EVENT_IDENTITY_LOST",
                                  "checkpoint replay retained an event outside the pending set",
                                  record.event.event_id),
                partitioning);
        }
        resumed.checkpoint.pending_events.push_back(original->second);
    }

    PartitionedDesDifferential differential;
    differential.compared = true;
    differential.partitioned_digest = resumed.committed_event_digest;
    differential.reference_digest = reference.committed_event_digest;
    differential.matched =
        resumed.termination == reference.termination &&
        resumed.logical_time_ps == reference.logical_time_ps &&
        same_event_sequence(resumed.committed_events, reference.committed_events) &&
        same_pending_events(resumed.checkpoint.pending_events,
                            reference.checkpoint.pending_events) &&
        resumed.checkpoint.completed_event_ids == reference.checkpoint.completed_event_ids &&
        resumed.checkpoint.subject_versions == reference.checkpoint.subject_versions;
    if (!differential.matched) {
        differential.mismatch_code = "PARTITIONED_DES_CHECKPOINT_REFERENCE_MISMATCH";
        if (partitioning.fallback_policy == PartitionedDesFallbackPolicy::SingleProcessReference) {
            const std::string mismatch_code = differential.mismatch_code;
            return fallback_result(reference, partitioning, mismatch_code, std::move(differential));
        }
        return failed_result(
            partition_failure(differential.mismatch_code,
                              "partitioned checkpoint replay differed from the authoritative "
                              "single-process resume"),
            partitioning);
    }

    PartitionedDesRunResult result;
    result.result = contract_success();
    result.execution_mode = PartitionedDesExecutionMode::Partitioned;
    result.selected_result = std::move(resumed);
    result.differential = std::move(differential);
    result.stream_records = suffix.stream_records;
    summarize(result, partitioning, suffix.state_summary.synchronization_window_count,
              suffix.state_summary.total_stream_record_count);
    return result;
}

PartitionedDesRunResult
PartitionedDesKernel::resume(const DesRunConfiguration &configuration,
                             const PartitionedDesCheckpointArchive &archive,
                             const PartitionedDesConfiguration &partitioning) const {
    const PartitionedDesCheckpointArchiveResult verified =
        parse_partitioned_des_checkpoint_archive(to_json(archive));
    if (!verified.succeeded()) {
        return failed_result(
            partition_failure("PARTITIONED_DES_ARCHIVE_INVALID",
                              "checkpoint archive must pass schema and content-digest validation"),
            partitioning);
    }
    const ContractResult archive_validation =
        validate_partitioned_des_checkpoint_archive(configuration, archive, partitioning);
    if (!archive_validation.succeeded()) {
        return failed_result(archive_validation, partitioning);
    }
    return resume(configuration, archive.checkpoint, partitioning);
}

std::string to_string(const PartitionedDesFallbackPolicy policy) {
    switch (policy) {
    case PartitionedDesFallbackPolicy::FailClosed:
        return "fail_closed";
    case PartitionedDesFallbackPolicy::SingleProcessReference:
        return "single_process_reference";
    }
    return "fail_closed";
}

std::string to_string(const PartitionedDesExecutionMode mode) {
    switch (mode) {
    case PartitionedDesExecutionMode::Partitioned:
        return "partitioned_des";
    case PartitionedDesExecutionMode::SingleProcessFallback:
        return "single_process_fallback";
    case PartitionedDesExecutionMode::Failed:
        return "failed";
    }
    return "failed";
}

std::string to_json(const PartitionedDesStateSummary &summary) {
    std::ostringstream out;
    out << "{\"schema_version\":\"" << escape_json_string(summary.schema_version)
        << "\",\"logical_time_ps\":" << summary.logical_time_ps
        << ",\"partition_count\":" << summary.partition_count
        << ",\"synchronization_window_count\":" << summary.synchronization_window_count
        << ",\"committed_event_count\":" << summary.committed_event_count
        << ",\"pending_event_count\":" << summary.pending_event_count
        << ",\"committed_event_digest\":\"" << escape_json_string(summary.committed_event_digest)
        << "\",\"provenance\":{"
        << "\"source_mode\":\"" << escape_json_string(to_string(summary.provenance.source_mode))
        << "\",\"calibration_level\":\""
        << escape_json_string(to_string(summary.provenance.calibration_level))
        << "\",\"allowed_claim_scope\":\""
        << escape_json_string(to_string(summary.provenance.allowed_claim_scope))
        << "\",\"source_id\":\"" << escape_json_string(summary.provenance.source_id)
        << "\",\"generation_path\":\"" << escape_json_string(summary.provenance.generation_path)
        << "\",\"capture_or_generation_time\":\""
        << escape_json_string(summary.provenance.capture_or_generation_time)
        << "\",\"upstream_tooling\":\"" << escape_json_string(summary.provenance.upstream_tooling)
        << "\",\"trace_kind\":\"" << escape_json_string(summary.provenance.trace_kind)
        << "\",\"notes\":[";
    for (size_t index = 0; index < summary.provenance.notes.size(); ++index) {
        if (index != 0) {
            out << ',';
        }
        out << '\"' << escape_json_string(summary.provenance.notes[index]) << '\"';
    }
    out << "]},\"validation_lane\":\"" << escape_json_string(summary.validation_lane)
        << "\",\"claim_scope\":\"" << escape_json_string(summary.claim_scope)
        << "\",\"stream_record_count\":" << summary.stream_record_count
        << ",\"total_stream_record_count\":" << summary.total_stream_record_count
        << ",\"stream_records_truncated\":" << (summary.stream_records_truncated ? "true" : "false")
        << "}";
    return out.str();
}

} // namespace Core
} // namespace TileSim
