#include "S6_Fabric/CreditLinkCycleModel.h"

#include <algorithm>
#include <sstream>
#include <stdexcept>

namespace TileSim {
namespace Fabric {

namespace {

std::string structural_hash() {
    return "credit_link:v1:vc=2:q=4:flit=16:pipe=2:rx=4:service=2";
}

} // namespace

Core::CycleBoundaryState make_credit_link_des_boundary(
    const std::string &run_id, const std::string &attempt_id, const std::string &transfer_id,
    const std::string &flow_id, const std::uint64_t boundary_time_ps,
    const std::uint64_t expected_total_bytes, const std::string &des_committed_event_digest,
    const bool round_robin_cursor_known, const std::size_t round_robin_next_vc) {
    Core::CycleBoundaryState boundary;
    boundary.run_id = run_id;
    boundary.attempt_id = attempt_id;
    boundary.des_committed_event_digest = des_committed_event_digest;
    boundary.boundary_time_ps = boundary_time_ps;
    boundary.transfer_id = transfer_id;
    boundary.flow_id = flow_id;
    boundary.total_bytes = expected_total_bytes;
    boundary.virtual_channel_count = kCreditLinkVirtualChannels;
    boundary.queue_capacity_flits = kCreditLinkQueueDepthFlits;
    boundary.queue_occupancy_flits = {0, 0};
    boundary.available_credits = {kCreditLinkQueueDepthFlits, kCreditLinkQueueDepthFlits};
    boundary.in_flight_flits = {0, 0};
    boundary.round_robin_next_vc = round_robin_next_vc;
    boundary.link_pipeline_stages = kCreditLinkPipelineStages;
    boundary.receive_buffer_capacity_flits = kCreditLinkReceiveDepthFlits;
    boundary.structural_state_hash = structural_hash();
    boundary.recoverability = round_robin_cursor_known ? Core::BoundaryRecoverability::Exact
                                                       : Core::BoundaryRecoverability::Bounded;
    boundary.sensitivity_variant_count = round_robin_cursor_known ? 1 : 2;
    return boundary;
}

CreditLinkReferenceModel::CreditLinkReferenceModel() {
    reset();
}

void CreditLinkReferenceModel::reset() {
    queues_.assign(kCreditLinkVirtualChannels, {});
    credits_.assign(kCreditLinkVirtualChannels, kCreditLinkQueueDepthFlits);
    pipeline_.assign(kCreditLinkPipelineStages, {});
    pipeline_valid_.assign(kCreditLinkPipelineStages, false);
    receive_buffer_.clear();
    service_remaining_ = 0;
    round_robin_next_vc_ = 0;
    cycle_ = 0;
    accepted_bytes_ = 0;
    delivered_bytes_ = 0;
    stall_cycles_ = 0;
}

bool CreditLinkReferenceModel::input_ready(const CreditLinkInput &input) const {
    if (input.virtual_channel >= kCreditLinkVirtualChannels || input.message_bytes == 0) {
        return false;
    }
    const std::size_t flits =
        (input.message_bytes + kCreditLinkFlitBytes - 1) / kCreditLinkFlitBytes;
    return queues_[input.virtual_channel].empty() && flits <= kCreditLinkQueueDepthFlits;
}

std::size_t CreditLinkReferenceModel::pipeline_occupancy() const {
    return static_cast<std::size_t>(
        std::count(pipeline_valid_.begin(), pipeline_valid_.end(), true));
}

CreditLinkSnapshot CreditLinkReferenceModel::snapshot(const CreditLinkInput &input) const {
    CreditLinkSnapshot result;
    result.input_ready = input_ready(input);
    result.cycle = cycle_;
    result.accepted_bytes = accepted_bytes_;
    result.delivered_bytes = delivered_bytes_;
    result.available_credits = credits_;
    result.link_pipeline_occupancy = pipeline_occupancy();
    result.receive_buffer_occupancy_flits = receive_buffer_.size();
    result.downstream_remaining_service_cycles = service_remaining_;
    result.flow_control_stall_cycles = stall_cycles_;
    for (const auto &queue : queues_) {
        result.queue_occupancy_flits.push_back(queue.size());
    }
    return result;
}

CreditLinkSnapshot CreditLinkReferenceModel::step(const CreditLinkInput &input,
                                                  const bool allow_injection) {
    const bool ready_before_edge = input_ready(input);
    const bool accept = allow_injection && input.valid && ready_before_edge;
    const bool pop_receive = !receive_buffer_.empty() && service_remaining_ == 1;
    const bool pipeline_tail_valid = pipeline_valid_.back();
    const bool accept_pipeline_tail =
        pipeline_tail_valid &&
        (receive_buffer_.size() < kCreditLinkReceiveDepthFlits || pop_receive);
    const bool advance_pipeline = !pipeline_tail_valid || accept_pipeline_tail;

    bool grant = false;
    std::size_t grant_vc = 0;
    if (advance_pipeline) {
        for (std::size_t offset = 0; offset < kCreditLinkVirtualChannels; ++offset) {
            const std::size_t candidate =
                (round_robin_next_vc_ + offset) % kCreditLinkVirtualChannels;
            if (!queues_[candidate].empty() && credits_[candidate] > 0) {
                grant = true;
                grant_vc = candidate;
                break;
            }
        }
    }

    CreditLinkSnapshot edge;
    edge.input_ready = ready_before_edge;
    edge.input_accepted = accept;
    edge.grant_valid = grant;
    edge.grant_virtual_channel = grant_vc;

    Flit completed_flit;
    if (pop_receive) {
        completed_flit = receive_buffer_.front();
        receive_buffer_.pop_front();
        delivered_bytes_ += completed_flit.valid_bytes;
        ++credits_[completed_flit.virtual_channel];
        if (completed_flit.tail) {
            edge.completion_valid = true;
            edge.completion_message_id = completed_flit.message_id;
        }
    }

    if (accept_pipeline_tail) {
        receive_buffer_.push_back(pipeline_.back());
    }

    if (advance_pipeline) {
        for (std::size_t stage = kCreditLinkPipelineStages - 1; stage > 0; --stage) {
            pipeline_[stage] = pipeline_[stage - 1];
            pipeline_valid_[stage] = pipeline_valid_[stage - 1];
        }
        pipeline_valid_[0] = grant;
        if (grant) {
            pipeline_[0] = queues_[grant_vc].front();
            queues_[grant_vc].pop_front();
            --credits_[grant_vc];
            round_robin_next_vc_ = (grant_vc + 1) % kCreditLinkVirtualChannels;
        }
    } else if (std::any_of(queues_.begin(), queues_.end(),
                           [](const auto &queue) { return !queue.empty(); })) {
        ++stall_cycles_;
    }

    if (accept) {
        const std::size_t flit_count =
            (input.message_bytes + kCreditLinkFlitBytes - 1) / kCreditLinkFlitBytes;
        std::size_t remaining = input.message_bytes;
        for (std::size_t index = 0; index < flit_count; ++index) {
            Flit flit;
            flit.message_id = input.message_id;
            flit.valid_bytes = std::min(remaining, kCreditLinkFlitBytes);
            flit.virtual_channel = input.virtual_channel;
            flit.tail = index + 1 == flit_count;
            queues_[input.virtual_channel].push_back(flit);
            remaining -= flit.valid_bytes;
        }
        accepted_bytes_ += input.message_bytes;
    }

    if (receive_buffer_.empty()) {
        service_remaining_ = 0;
    } else if (pop_receive || service_remaining_ == 0) {
        service_remaining_ = kCreditLinkServiceCycles;
    } else {
        --service_remaining_;
    }

    ++cycle_;
    CreditLinkSnapshot result = snapshot(input);
    result.input_accepted = edge.input_accepted;
    result.grant_valid = edge.grant_valid;
    result.grant_virtual_channel = edge.grant_virtual_channel;
    result.completion_valid = edge.completion_valid;
    result.completion_message_id = edge.completion_message_id;
    return result;
}

Core::CycleBoundaryState CreditLinkReferenceModel::export_boundary(
    const std::string &run_id, const std::string &attempt_id, const std::string &transfer_id,
    const std::string &flow_id, const std::uint64_t boundary_time_ps,
    const std::string &des_digest) const {
    Core::CycleBoundaryState boundary = make_credit_link_des_boundary(
        run_id, attempt_id, transfer_id, flow_id, boundary_time_ps,
        std::max<std::uint64_t>(accepted_bytes_, 1), des_digest, true, round_robin_next_vc_);
    boundary.accepted_bytes = accepted_bytes_;
    boundary.delivered_bytes = delivered_bytes_;
    boundary.available_credits = credits_;
    boundary.link_pipeline_occupancy = pipeline_occupancy();
    boundary.receive_buffer_occupancy_flits = receive_buffer_.size();
    boundary.downstream_remaining_service_cycles = service_remaining_;
    boundary.queue_occupancy_flits.clear();
    boundary.in_flight_flits.clear();
    for (const auto &queue : queues_) {
        boundary.queue_occupancy_flits.push_back(queue.size());
        boundary.in_flight_flits.push_back(queue.size());
    }
    return boundary;
}

} // namespace Fabric
} // namespace TileSim
