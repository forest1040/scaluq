#include "accelerate_dense.hpp"

#include <vecLib/cblas.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstdlib>
#include <limits>
#include <new>
#include <scaluq/util/utility.hpp>
#include <string_view>
#include <type_traits>
#include <vector>

namespace scaluq::internal {
namespace {
using Amplitude = Complex<Precision::F32>;
using HostMatrix = Matrix<Precision::F32, ExecutionSpace::Host>;
using HostStates = StateVectorBatched<Precision::F32, ExecutionSpace::Host>;

// Complex<F32> stores two floats in real, imaginary order, matching CBLAS storage.
static_assert(std::is_standard_layout_v<Amplitude> && sizeof(Amplitude) == 2 * sizeof(float));

constexpr int min_targets = 6;
constexpr int max_targets = 8;
constexpr std::uint64_t min_rows = 16;
constexpr std::uint64_t tile_rows = 1024;

bool accelerate_enabled() {
    const char* value = std::getenv("SCALUQ_ACCELERATE");
    return !value || std::string_view(value) != "0";
}
}  // namespace

bool try_apply_accelerate_dense(std::uint64_t target_mask,
                                const HostMatrix& matrix,
                                HostStates& states) {
    const auto target_count = std::popcount(target_mask);
    if (target_count < min_targets || target_count > max_targets || target_mask >= states.dim()) {
        return false;
    }
    const auto dimension = 1ULL << target_count;
    const auto dim = static_cast<int>(dimension);
    const auto rows = states.flat_dim() >> target_count;
    if (rows < min_rows || matrix.extent(0) != dimension || matrix.extent(1) != dimension ||
        matrix.stride(1) != 1 || matrix.stride(0) > std::numeric_limits<int>::max() ||
        !accelerate_enabled()) {
        return false;
    }

    const bool contiguous = target_mask == dimension - 1 && states._raw.stride(1) == 1 &&
                            states._raw.stride(0) == states.dim();
    // Above one tile, packing can erase the gain for the smallest matrix size.
    if (!contiguous && target_count == min_targets && rows > tile_rows) return false;

    thread_local std::vector<Amplitude> input;
    thread_local std::vector<Amplitude> output;
    const auto elements = std::min(rows, tile_rows) * dim;
    try {
        output.resize(elements);
        if (!contiguous) input.resize(elements);
    } catch (const std::bad_alloc&) {
        return false;
    }

    std::array<std::uint64_t, 1 << max_targets> offsets;
    std::array<Amplitude*, tile_rows> state_blocks;
    if (!contiguous) {
        const auto outer_mask = (states.dim() - 1) & ~target_mask;
        const auto stride = states._raw.stride(1);
        for (int i = 0; i < dim; ++i) {
            offsets[i] = insert_zero_at_mask_positions(i, outer_mask) * stride;
        }
    }

    SpaceType<ExecutionSpace::Host>().fence();
    const Amplitude one(1.f, 0.f);
    const Amplitude zero(0.f, 0.f);
    for (std::uint64_t first = 0; first < rows; first += tile_rows) {
        const auto count = static_cast<int>(std::min(rows - first, tile_rows));
        auto* block = contiguous ? states._raw.data() + first * dim : input.data();
        if (!contiguous) {
            for (int row = 0; row < count; ++row) {
                const auto basis = insert_zero_at_mask_positions(first + row, target_mask);
                state_blocks[row] = &states.at_unsafe(basis);
                for (int col = 0; col < dim; ++col) {
                    block[row * dim + col] = state_blocks[row][offsets[col]];
                }
            }
        }

        // Each input is a row vector. Transpose the gate without conjugating it.
        // Use the CBLAS interface accepting interleaved complex storage via void pointers.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
        cblas_cgemm(CblasRowMajor,
                    CblasNoTrans,
                    CblasTrans,
                    count,
                    dim,
                    dim,
                    &one,
                    block,
                    dim,
                    matrix.data(),
                    static_cast<int>(matrix.stride(0)),
                    &zero,
                    output.data(),
                    dim);
#pragma GCC diagnostic pop

        if (contiguous) {
            std::copy_n(output.data(), count * dim, block);
        } else {
            for (int row = 0; row < count; ++row) {
                for (int col = 0; col < dim; ++col) {
                    state_blocks[row][offsets[col]] = output[row * dim + col];
                }
            }
        }
    }
    return true;
}
}  // namespace scaluq::internal
