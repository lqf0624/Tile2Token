#ifndef TILESIM_S9_METRICS_EVIDENCE_CONTRACTS_H
#define TILESIM_S9_METRICS_EVIDENCE_CONTRACTS_H

#include "Core/PlatformContracts.h"
#include "Core/SimulationTypes.h"

#include <string>
#include <vector>

namespace TileSim {
namespace S9 {

inline constexpr const char *kReportFieldEvidenceMapSchemaVersion =
    "tilesim.s9.report_field_evidence_map.v1alpha1";

struct ReportFieldEvidenceRule {
    std::string report_kind;
    std::string field_path;
    std::string source_object;
    std::string computation_rule;
    std::string validation_check;
    std::string allowed_claim;
};

const std::vector<ReportFieldEvidenceRule> &report_field_evidence_rules();
Core::ContractResult
validate_report_field_evidence_rules(const std::vector<ReportFieldEvidenceRule> &rules);
std::string report_field_evidence_map_json();

void apply_tail_attribution_audit(Core::TailCauseChainReport &report);

} // namespace S9
} // namespace TileSim

#endif // TILESIM_S9_METRICS_EVIDENCE_CONTRACTS_H
