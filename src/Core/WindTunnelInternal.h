#pragma once

#include "Core/WindTunnel.h"
#include "S9_Metrics/EvidenceContracts.h"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

// Shared implementation details. The installed API stays in Core/WindTunnel.h.
namespace TileSim::Core::wind_tunnel {

// Persisted artifact ID used by existing evidence envelopes and replay archives.
inline constexpr char kRunEvidenceArtifactId[] = "week8-run-evidence";
inline constexpr std::uint64_t kMaxDesignSpaceManifestTransfers = 100000;

struct ExecutionObservationAudit {
    bool structurally_valid = false;
    double end_to_end_latency_us = 0.0;
    uint64_t runtime_event_count = 0;
    uint64_t fabric_record_count = 0;
};

struct HeldOutGateAudit {
    bool has_held_out_real_context = false;
    bool passed = false;
};

// Provenance and independent evidence checks
std::string to_lower_copy(std::string value);
bool apply_trace_provenance_overrides(TraceProvenance &provenance, const ExecutionMode mode,
                                      const std::string &source_mode_arg,
                                      const std::string &calibration_level_arg,
                                      const std::string &claim_scope_arg);
bool same_trace_provenance(const TraceProvenance &left, const TraceProvenance &right);
bool supported_trace_provenance(const TraceProvenance &provenance);
ExecutionObservationAudit
audit_execution_observation(const SubsystemExecutionResult &execution_result);
bool execution_observation_matches_artifacts(const ExecutionObservationAudit &execution,
                                             const S7ExecutionEnvelope &envelope,
                                             const WindTunnelRunSummary &summary);
HeldOutGateAudit audit_held_out_gate(const MetricsReport &metrics,
                                     const ExecutionObservationAudit &execution,
                                     const S7ExecutionEnvelope &envelope,
                                     const ValidationReport &validation,
                                     const WindTunnelRunSummary &summary);

// Artifact production and runtime views
std::string range_label(const SubsystemId from, const SubsystemId to);
WindTunnelArtifact &ensure_artifact(WindTunnelRunResult &result, const std::string &artifact_id);
std::string artifact_evidence_requirement(const std::string &artifact_id);
std::string execution_replay_to_json(const std::string &run_id,
                                     const SubsystemExecutionResult &execution,
                                     const S7ResourceSemanticReport *resource_report);
std::string artifact_absence_reason(const std::string &state);
std::string runtime_event_trace_to_json(const std::string &run_id,
                                        const S1RuntimeEventTrace &trace);
std::string runtime_event_summary_to_json(const std::string &run_id,
                                          const S1RuntimeEventSummary &summary);
std::string
runtime_request_summaries_to_json(const std::string &run_id,
                                  const std::map<std::string, S1RuntimeRequestSummary> &summaries);
std::string
runtime_analysis_to_json(const std::string &run_id, const S1RuntimeEventTrace &trace,
                         const S1RuntimeEventSummary &summary,
                         const std::map<std::string, S1RuntimeRequestSummary> &request_summaries);

// Cross-report evidence links
StructuredSubjectRef make_subject(const std::string &kind, const std::string &id);
void bind_metrics_topology_domains(const std::string &run_id,
                                   const Fabric::TopologySpec &topology,
                                   MetricsReport &metrics);
std::vector<DesPartitionSpec>
make_run_bound_des_partitions(const SimulationEventIngressBatch &events);
void bind_tail_evidence(const std::string &run_id, const MetricsReport &metrics,
                        TailCauseChainReport *tail, const std::string &request_id,
                        const std::string &request_pointer,
                        const FabricPhaseContributionRecord *phase,
                        const std::string &phase_pointer);
void bind_f6b_contracts(const std::string &run_id, MetricsReport &metrics,
                        TailCauseChainReport *tail, S7ExecutionEnvelope &envelope,
                        ValidationReport &validation, const RunBoundDesEvidence *run_bound_des);
StructuredEvidenceRef make_evidence_ref(const std::string &run_id,
                                        const std::string &artifact_id,
                                        const std::string &schema_identity,
                                        const std::string &json_pointer,
                                        const StructuredSubjectRef &subject,
                                        const std::string &availability = "available");
std::string request_attribution_json(const WindTunnelRunRequest &request,
                                     const S7HostResult &host_result,
                                     const MetricsReport &metrics_report,
                                     const ValidationReport &validation_report,
                                     const std::string &run_id);

// Fidelity selection and resolution reporting
std::string normalize_requested_granularity_tier(const std::string &requested);
MultiGranularityProfile build_multi_granularity_profile(const WindTunnelRunRequest &request,
                                                        const S7HostResult &host_result);
ResolvedFidelityProfile build_resolved_fidelity_profile(const WindTunnelRunRequest &request,
                                                        const S7HostResult &host_result);
std::string fidelity_resolution_record_to_json(const FidelityResolutionRecord &record);
void populate_metrics_resolution_control(MetricsReport &metrics_report,
                                         const ResolvedFidelityProfile &profile);
void append_fidelity_scope_evidence(TailCauseChainReport &report,
                                    const ResolvedFidelityProfile &profile);
void populate_validation_resolution_control(ValidationReport &validation_report,
                                            const ResolvedFidelityProfile &profile);

// Bottlenecks and design candidates
BottleneckReport build_bottleneck_report(const S7HostResult &host_result);
DesignSpaceReport build_design_space_report(const WindTunnelRunRequest &request,
                                            const WindTunnelRunResult &result,
                                            const MetricsReport &metrics_report,
                                            const ValidationReport &validation_report,
                                            const TailCauseChainReport *tail_cause_chain_report,
                                            const S7HostResult &host_result);

} // namespace TileSim::Core::wind_tunnel
