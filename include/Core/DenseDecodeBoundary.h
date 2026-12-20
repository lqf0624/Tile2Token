#pragma once
#include "Core/DensePrefillBoundary.h"
namespace TileSim::Core {
struct DenseResidentKVBoundary {
    std::string model_id, model_revision, owner, pool, producer_call_id, owner_state;
    uint64_t context_tokens = 0, ready_time_ps = 0;
    std::vector<std::string> tp_placement;
    Memory::KVCacheStateMachineConfig config;
};
struct DenseDecodeBoundary {
    DensePrefillBoundary execution;
    DenseResidentKVBoundary resident;
};
void enable_prefill_kv_write(DensePrefillBoundary &);
DenseResidentKVBoundary make_dense_resident_kv_boundary(const DensePrefillBoundary &,
                                                        const ResourceBoundaryExecutionResult &);
std::string export_dense_resident_kv_boundary(const DenseResidentKVBoundary &);
DenseResidentKVBoundary import_dense_resident_kv_boundary(const std::string &);
DenseDecodeBoundary prepare_dense_decode_boundary(const std::string &,
                                                  const DenseResidentKVBoundary &,
                                                  const std::string &topology);
void validate_dense_decode_boundary(const DenseDecodeBoundary &, const std::string &topology);
std::string export_dense_decode_boundary(const DenseDecodeBoundary &, const std::string &topology);
DenseDecodeBoundary import_dense_decode_boundary(const std::string &, const std::string &topology);
} // namespace TileSim::Core
