#pragma once
#include "Core/DenseModelExecution.h"
namespace TileSim::Core {
uint64_t tilelang_output_slice_count(const TileLangSelection &);
void validate_tilelang_model_config(const DenseExecutionProfile &);
// Verify semantic consumption; return explicit usage evidence for exact-shape families.
std::string validate_tilelang_selection_consumption(const DenseExecutionProfile &,
    const std::vector<ResourceOperationRecord> &);
void apply_tilelang_rank_costs(const DenseExecutionProfile &, std::vector<FragmentResourceIntent> &);
std::map<std::string, uint64_t> tilelang_buffer_capacities(const DenseExecutionProfile &, uint64_t ranks = 1, const std::vector<std::string> &participants = {});
std::vector<FragmentResourceIntent>
expand_distinct_rank_programs(const DenseExecutionProfile &, const Runtime::ModelExecutionCall &,
                             const std::vector<std::string> &, const std::vector<FragmentResourceIntent> &);
std::vector<FragmentResourceIntent>
expand_tilelang_model_kernels(const DenseExecutionProfile &, const Runtime::ModelExecutionCall &,
                              const std::vector<FragmentResourceIntent> &);
} // namespace TileSim::Core
