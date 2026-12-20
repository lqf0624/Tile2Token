#include "Core/S2CollectiveLowering.h"

#include <stdexcept>

namespace TileSim {
namespace Core {

namespace {

std::string default_collective_id(const S2Kernel& kernel, size_t index) {
    return kernel.kernel_id + "::collective" + std::to_string(index);
}

std::string lower_phase_name(const S2Kernel& kernel) {
    const std::string op = kernel.op_type.empty() ? "compiler_lowering" : kernel.op_type;
    const std::string backend = kernel.backend.empty() ? "generic" : kernel.backend;
    return op + "::" + backend;
}

} // namespace

void S2CollectiveLowering::validate(const S2KernelTrace& trace) const {
    if (trace.kernels.empty()) {
        throw std::runtime_error("S2 kernel trace has no kernels");
    }

    for (const auto& kernel : trace.kernels) {
        if (kernel.kernel_id.empty()) {
            throw std::runtime_error("S2 kernel is missing kernel_id");
        }
        if (kernel.collectives.empty()) {
            throw std::runtime_error("S2 kernel " + kernel.kernel_id + " has no collectives to lower into S6");
        }

        for (size_t i = 0; i < kernel.collectives.size(); ++i) {
            const auto& collective = kernel.collectives[i];
            if (collective.message_size_bytes == 0) {
                throw std::runtime_error("S2 kernel collective " + default_collective_id(kernel, i) + " has zero message_size_bytes");
            }
            if (collective.participants.empty()) {
                throw std::runtime_error("S2 kernel collective " + default_collective_id(kernel, i) + " has no participants");
            }
        }
    }
}

std::vector<Fabric::RequestSpec> S2CollectiveLowering::lower(const S2KernelTrace& trace) const {
    validate(trace);

    std::vector<Fabric::RequestSpec> requests;
    for (const auto& kernel : trace.kernels) {
        for (size_t i = 0; i < kernel.collectives.size(); ++i) {
            const auto& collective = kernel.collectives[i];
            Fabric::RequestSpec req;
            req.request_id = collective.collective_id.empty() ? default_collective_id(kernel, i) : collective.collective_id;
            req.batch_id = kernel.fusion_group_id.empty() ? kernel.kernel_id : kernel.fusion_group_id;
            req.phase = lower_phase_name(kernel);
            req.collective_type = collective.collective_type.empty() ? "AllReduce" : collective.collective_type;
            req.message_size_bytes = static_cast<size_t>(collective.message_size_bytes);
            req.tp_degree = static_cast<int>(collective.participants.size());
            req.participants = collective.participants;
            requests.push_back(req);
        }
    }
    return requests;
}

} // namespace Core
} // namespace TileSim
