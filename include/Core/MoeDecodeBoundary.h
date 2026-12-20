#pragma once
#include "Core/DenseDecodeBoundary.h"
#include "Core/MoeCallBoundary.h"
namespace TileSim::Core {
struct MoeResidentKVBoundary {
    DenseResidentKVBoundary kv;
    std::string model_profile_sha256;
    std::string producer_source_json, producer_source_sha256;
};
struct MoeDecodeBoundary {
    DensePrefillBoundary execution;
    MoeResidentKVBoundary resident;
};
// A completed original Prefill owner produces the written KV boundary.
MoeResidentKVBoundary make_moe_resident_kv_boundary(const DensePrefillBoundary &,
                                                    const ResourceBoundaryExecutionResult &,
                                                    const std::string &topology);
void enable_moe_prefill_kv_write(DensePrefillBoundary &);
std::string export_moe_resident_kv_boundary(const MoeResidentKVBoundary &);
MoeResidentKVBoundary import_moe_resident_kv_boundary(const std::string &);
MoeDecodeBoundary prepare_moe_decode_boundary(const std::string &, const MoeResidentKVBoundary &,
                                              const std::string &topology);
void validate_moe_decode_boundary(const MoeDecodeBoundary &, const std::string &topology);
std::string export_moe_decode_boundary(const MoeDecodeBoundary &, const std::string &topology);
MoeDecodeBoundary import_moe_decode_boundary(const std::string &, const std::string &topology);
} // namespace TileSim::Core
