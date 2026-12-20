#pragma once
#include "Core/ResourceSemanticContracts.h"

#include <map>
#include <set>
#include <string>
#include <tuple>
#include <vector>

namespace TileSim::Core {
// Structure only. Device time still belongs to the selected device service
// model, and host submission belongs to the runtime.
using DeviceCommandCoordinate = std::tuple<bool, std::string, uint64_t, uint64_t, uint64_t>;
struct DeviceCommandRule {
    std::string implementation;
    uint64_t kernel_commands = 1, split_k_parts = 1;
    std::vector<uint64_t> setup_bytes;
};
struct DeviceCommandProgram {
    std::string source_id, source_mode;
    std::map<DeviceCommandCoordinate, DeviceCommandRule> rules;
};
struct DeviceCommandIdentity {
    std::string logical_operation_id, implementation;
};
DeviceCommandProgram parse_device_command_program(const std::string &json);
std::vector<FragmentResourceIntent>
expand_device_command_program(const DeviceCommandProgram &program, bool prefill,
                              uint64_t element_bytes,
                              const std::vector<FragmentResourceIntent> &input,
                              std::map<std::string, DeviceCommandIdentity> &identities,
                              std::set<DeviceCommandCoordinate> &consumed);
} // namespace TileSim::Core
