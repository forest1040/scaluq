#pragma once

#include <scaluq/state/state_vector_batched.hpp>

namespace scaluq::internal {
// Returns false with the input amplitudes intact if the kernel declines the update.
bool try_apply_accelerate_dense(std::uint64_t target_mask,
                                const Matrix<Precision::F32, ExecutionSpace::Host>& matrix,
                                StateVectorBatched<Precision::F32, ExecutionSpace::Host>& states);
}  // namespace scaluq::internal
