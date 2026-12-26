#include "ane_dense.hpp"

#include <algorithm>
#include <ane/ane.hpp>
#include <array>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <scaluq/util/utility.hpp>
#include <string_view>
#include <vector>

namespace scaluq::internal {
namespace {
using HostStates = StateVectorBatched<Precision::F32, ExecutionSpace::Host>;
using HostMatrix = Matrix<Precision::F32, ExecutionSpace::Host>;
using Amplitude = Complex<Precision::F32>;

constexpr std::size_t target_count = 8;
constexpr std::size_t dimension = 1ULL << target_count;
constexpr std::size_t width = 2 * dimension;
constexpr std::size_t min_rows = 640;
constexpr std::size_t max_rows = 1024;
constexpr int fractional_bits = 20;
constexpr std::size_t matrix_bytes = dimension * dimension * sizeof(Amplitude);

bool ane_enabled() {
    const char* value = std::getenv("SCALUQ_ANE");
    return value && std::string_view(value) == "1";
}

// With both operands bounded by one, a width-512 dot product stays within the
// fixed-point accumulator range at 20 fractional bits. The comparison also rejects NaNs.
bool fits_operand(float value) { return std::abs(value) <= 1.f; }

struct Workspace {
    std::unique_ptr<ane::session> session;
    std::array<std::byte, matrix_bytes> previous_matrix;
    bool has_matrix = false;
    std::size_t lhs_index = 0;
    std::size_t rhs_index = 0;
    std::vector<float> input;
    std::vector<float> output;

    explicit Workspace(std::size_t rows) : input(rows * width), output(rows * width) {}

    bool load_matrix(const HostMatrix& matrix, std::size_t rows) {
        if (has_matrix && std::memcmp(previous_matrix.data(), matrix.data(), matrix_bytes) == 0)
            return true;

        std::vector<float> rhs(width * width);
        for (std::size_t i = 0; i < dimension; ++i) {
            for (std::size_t j = 0; j < dimension; ++j) {
                const auto value = matrix(i, j);
                if (!fits_operand(value.real()) || !fits_operand(value.imag())) return false;
                // Row vectors multiply the transpose of [[Re U, -Im U], [Im U, Re U]].
                rhs[j * width + i] = rhs[(j + dimension) * width + i + dimension] = value.real();
                rhs[j * width + i + dimension] = value.imag();
                rhs[(j + dimension) * width + i] = -value.imag();
            }
        }

        if (!session) {
            session = std::make_unique<ane::session>(ane_matmul{rows, width, width, 0, 0},
                                                     ane::binary_point(fractional_bits));
            lhs_index = session->tensor_index(ANE_INPUT, "lhs");
            rhs_index = session->tensor_index(ANE_INPUT, "rhs");
        }
        session->write(rhs_index, rhs.data(), rhs.size());
        std::memcpy(previous_matrix.data(), matrix.data(), matrix_bytes);
        has_matrix = true;
        return true;
    }
};
}  // namespace

bool try_apply_ane_dense(std::uint64_t target_mask, const HostMatrix& matrix, HostStates& states) {
    if (!ane_enabled() || std::popcount(target_mask) != target_count ||
        target_mask >= states.dim() || matrix.extent(0) != dimension ||
        matrix.extent(1) != dimension || !matrix.span_is_contiguous()) {
        return false;
    }
    const std::size_t groups = states.dim() / dimension;
    if (groups > max_rows || states.batch_size() > max_rows / groups) return false;
    const std::size_t rows = states.batch_size() * groups;
    if (rows < min_rows) return false;

    // ane-native cannot open two live sessions for the same model. Keep one bounded
    // workspace, and let concurrent callers use the CPU while it is occupied.
    static std::mutex mutex;
    static std::unique_ptr<Workspace> workspace;
    std::unique_lock lock(mutex, std::try_to_lock);
    if (!lock.owns_lock()) return false;

    try {
        if (!workspace || workspace->input.size() != rows * width) {
            workspace = std::make_unique<Workspace>(rows);
        }
        const auto outer_mask = (states.dim() - 1) & ~target_mask;
        std::array<std::uint64_t, dimension> offsets;
        for (std::size_t i = 0; i < dimension; ++i) {
            offsets[i] = insert_zero_at_mask_positions(i, outer_mask);
        }
        std::array<std::uint64_t, max_rows> bases;
        for (std::size_t i = 0; i < groups; ++i) {
            bases[i] = insert_zero_at_mask_positions(i, target_mask);
        }

        SpaceType<ExecutionSpace::Host>().fence();
        for (std::size_t batch = 0; batch < states.batch_size(); ++batch) {
            for (std::size_t group = 0; group < groups; ++group) {
                auto* packed = workspace->input.data() + (batch * groups + group) * width;
                for (std::size_t i = 0; i < dimension; ++i) {
                    const auto value = states.at_unsafe(batch, bases[group] | offsets[i]);
                    packed[i] = value.real();
                    packed[dimension + i] = value.imag();
                }
            }
        }
        if (!std::ranges::all_of(workspace->input, fits_operand) ||
            !workspace->load_matrix(matrix, rows)) {
            return false;
        }

        workspace->session->write(
            workspace->lhs_index, workspace->input.data(), workspace->input.size());
        workspace->session->evaluate();
        workspace->session->read(0, workspace->output.data(), workspace->output.size());
        if (!std::ranges::all_of(workspace->output, [](float x) { return std::isfinite(x); })) {
            return false;
        }

        for (std::size_t batch = 0; batch < states.batch_size(); ++batch) {
            for (std::size_t group = 0; group < groups; ++group) {
                const auto* result = workspace->output.data() + (batch * groups + group) * width;
                for (std::size_t i = 0; i < dimension; ++i) {
                    states.at_unsafe(batch, bases[group] | offsets[i]) =
                        Amplitude(result[i], result[dimension + i]);
                }
            }
        }
        return true;
    } catch (const ane::error&) {
        workspace.reset();
        return false;
    } catch (const std::bad_alloc&) {
        return false;
    }
}
}  // namespace scaluq::internal
