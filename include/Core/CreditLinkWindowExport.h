#pragma once
#include "Core/LayerAdapters.h"
#include "S6_Fabric/CreditLinkCycleModel.h"
namespace TileSim::Core {
struct CreditLinkWindowSelection {
    std::string window_id, source_endpoint, destination_endpoint;
    uint64_t measurement_start_ps = 0, measurement_end_ps = 0, clock_period_ps = 0;
    std::map<std::string, size_t> virtual_channels;
    size_t drain_cycle_limit = 100000;
    uint64_t timeout_ms = 10000;
};
struct CreditLinkMessageIdentity {
    uint64_t message_id = 0, byte_offset = 0, bytes = 0, release_time_ps = 0;
    std::string demand_id, operation_id, fragment_id, partition_reference, data_request_id;
    uint64_t source_ready_time_ps = 0;
    size_t path_hop_index = 0;
    std::string ingress_link_id;
};
struct ExportedCreditLinkWindow {
    CycleWindowRequest window;
    std::vector<Fabric::CreditLinkInput> messages;
    std::vector<CreditLinkMessageIdentity> identities;
    std::string claim_scope = "local_frozen_arrival_mechanism_replay";
};
// Reset origin is the beginning of a completed hosted DES run. No completed DES state is mutated.
ExportedCreditLinkWindow export_credit_link_window(const S7HostResult &host,
                                                   const CreditLinkWindowSelection &selection,
                                                   const CycleToolchainIdentity &toolchain);
CreditLinkWindowSelection parse_credit_link_selection(const JsonObject &object);
std::string to_json(const ExportedCreditLinkWindow &window);
} // namespace TileSim::Core
