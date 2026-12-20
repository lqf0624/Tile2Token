#pragma once
#include "Core/ResourceSemanticOperationContracts.h"
#include "S6_Fabric/ModularFabric.h"
#include <algorithm>
#include <stdexcept>

namespace TileSim::Fabric {
inline constexpr char systemc_name[] = "sue_systemc_scale_up";
std::unique_ptr<IFabricModule> make_systemc_module();

// Decide before ring expansion. A mixed/ambiguous domain must never lose a rank.
inline void select_whole_group(const TopologySpec &topology, Collective::CollectiveOperation &op) {
    const DomainSpec *owner = nullptr;
    for (const auto &d : topology.domains) {
        if (d.module_binding != systemc_name)
            continue;
        const auto hits =
            std::count_if(op.participants.begin(), op.participants.end(), [&](const auto &id) {
                return std::find(d.member_devices.begin(), d.member_devices.end(), id) !=
                       d.member_devices.end();
            });
        if (!hits)
            continue;
        if (owner || d.domain_type != FabricDomainKind::ScaleUp ||
            size_t(hits) != op.participants.size())
            throw std::runtime_error("SUE_GROUP_DOMAIN_MISMATCH");
        owner = &d;
    }
    if (!owner)
        return;
    if ((op.collective_type != "allreduce" && op.collective_type != "reducescatter" &&
         op.collective_type != "allgather" && op.collective_type != "alltoall") ||
        op.chunk_bytes || op.participants.size() < 2)
        throw std::runtime_error("SUE_UNSUPPORTED_COLLECTIVE_OR_CHUNK");
    op.algorithm = Collective::CollectiveAlgorithm::WholeGroup;
}

inline void bind_whole_group(TransferRequest &request, const std::vector<std::string> &members,
                             const DomainSpec &domain) {
    if (members.empty() && domain.module_binding != systemc_name)
        return;
    if (domain.module_binding != systemc_name || members.size() < 2)
        throw std::runtime_error("SUE_WHOLE_GROUP_REQUIRED");
    request.src_endpoints = request.dst_endpoints = members;
    request.participant_count = members.size();
}
} // namespace TileSim::Fabric
