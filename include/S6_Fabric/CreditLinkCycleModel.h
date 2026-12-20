#ifndef TILESIM_S6_FABRIC_CREDIT_LINK_CYCLE_MODEL_H
#define TILESIM_S6_FABRIC_CREDIT_LINK_CYCLE_MODEL_H

#include "Core/CycleRefinementContracts.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <vector>

namespace TileSim {
namespace Fabric {

inline constexpr std::size_t kCreditLinkVirtualChannels = 2;
inline constexpr std::size_t kCreditLinkQueueDepthFlits = 4;
inline constexpr std::size_t kCreditLinkFlitBytes = 16;
inline constexpr std::size_t kCreditLinkPipelineStages = 2;
inline constexpr std::size_t kCreditLinkReceiveDepthFlits = 4;
inline constexpr std::size_t kCreditLinkServiceCycles = 2;

struct CreditLinkInput {
    bool valid = false;
    std::size_t virtual_channel = 0;
    std::uint64_t message_id = 0;
    std::size_t message_bytes = 0;
    std::uint64_t release_cycle = 0;
};

struct CreditLinkSnapshot {
    bool input_ready = false;
    bool input_accepted = false;
    bool grant_valid = false;
    std::size_t grant_virtual_channel = 0;
    bool completion_valid = false;
    std::uint64_t completion_message_id = 0;
    std::size_t cycle = 0;
    std::uint64_t accepted_bytes = 0;
    std::uint64_t delivered_bytes = 0;
    std::vector<std::size_t> queue_occupancy_flits;
    std::vector<std::size_t> available_credits;
    std::size_t link_pipeline_occupancy = 0;
    std::size_t receive_buffer_occupancy_flits = 0;
    std::size_t downstream_remaining_service_cycles = 0;
    std::size_t flow_control_stall_cycles = 0;
};

Core::CycleBoundaryState make_credit_link_des_boundary(
    const std::string &run_id, const std::string &attempt_id, const std::string &transfer_id,
    const std::string &flow_id, std::uint64_t boundary_time_ps, std::uint64_t expected_total_bytes,
    const std::string &des_committed_event_digest, bool round_robin_cursor_known = true,
    std::size_t round_robin_next_vc = 0);

class CreditLinkReferenceModel {
  public:
    CreditLinkReferenceModel();

    void reset();
    CreditLinkSnapshot step(const CreditLinkInput &input, bool allow_injection = true);
    CreditLinkSnapshot snapshot(const CreditLinkInput &input = {}) const;
    Core::CycleBoundaryState
    export_boundary(const std::string &run_id, const std::string &attempt_id,
                    const std::string &transfer_id, const std::string &flow_id,
                    std::uint64_t boundary_time_ps, const std::string &des_digest) const;

  private:
    struct Flit {
        std::uint64_t message_id = 0;
        std::size_t valid_bytes = 0;
        std::size_t virtual_channel = 0;
        bool tail = false;
    };

    bool input_ready(const CreditLinkInput &input) const;
    std::size_t pipeline_occupancy() const;

    std::vector<std::deque<Flit>> queues_;
    std::vector<std::size_t> credits_;
    std::vector<Flit> pipeline_;
    std::vector<bool> pipeline_valid_;
    std::deque<Flit> receive_buffer_;
    std::size_t service_remaining_ = 0;
    std::size_t round_robin_next_vc_ = 0;
    std::size_t cycle_ = 0;
    std::uint64_t accepted_bytes_ = 0;
    std::uint64_t delivered_bytes_ = 0;
    std::size_t stall_cycles_ = 0;
};

} // namespace Fabric
} // namespace TileSim

#endif // TILESIM_S6_FABRIC_CREDIT_LINK_CYCLE_MODEL_H
