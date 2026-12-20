#ifndef TILESIM_CORE_EXTERNAL_BACKEND_CONTRACTS_H
#define TILESIM_CORE_EXTERNAL_BACKEND_CONTRACTS_H

#include "Core/PlatformContracts.h"

#include <cstdint>
#include <string>
#include <vector>

namespace TileSim {
namespace Core {

inline constexpr const char *kExternalBackendSchemaVersion = "tilesim.external_backend.v1";

struct ExternalBackendDescriptor {
    std::string schema_version = kExternalBackendSchemaVersion;
    std::string backend_id;
    std::string backend_kind;
    std::string backend_version;
    std::vector<std::string> supported_request_schemas;
    std::vector<std::string> supported_result_schemas;
    FidelityTier fidelity = FidelityTier::Analytical;
    bool available = false;
    bool deterministic = false;
    std::string unavailable_reason;
};

struct ExternalBackendRequest {
    std::string schema_version = kExternalBackendSchemaVersion;
    std::string request_schema;
    std::string result_schema;
    std::string backend_id;
    std::string required_backend_version;
    std::string run_id;
    std::string attempt_id;
    std::string object_id;
    std::string phase_id;
    std::uint64_t start_time_ps = 0;
    std::uint64_t input_bytes = 0;
    std::size_t input_credits = 0;
    std::uint64_t timeout_ms = 0;
};

struct ExternalBackendResult {
    std::string schema_version = kExternalBackendSchemaVersion;
    std::string result_schema;
    std::string backend_id;
    std::string backend_version;
    std::string run_id;
    std::string attempt_id;
    std::string object_id;
    std::string phase_id;
    int exit_code = 0;
    bool timed_out = false;
    bool completed = false;
    std::uint64_t start_time_ps = 0;
    std::uint64_t finish_time_ps = 0;
    std::uint64_t completed_bytes = 0;
    std::size_t consumed_credits = 0;
    std::size_t returned_credits = 0;
    std::string stderr_digest;
};

ContractResult validate_external_backend_request(const ExternalBackendDescriptor &descriptor,
                                                 const ExternalBackendRequest &request);
ContractResult validate_external_backend_result(const ExternalBackendDescriptor &descriptor,
                                                const ExternalBackendRequest &request,
                                                const ExternalBackendResult &result);

} // namespace Core
} // namespace TileSim

#endif // TILESIM_CORE_EXTERNAL_BACKEND_CONTRACTS_H
