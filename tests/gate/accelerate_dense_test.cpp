#include "../../src/gate/accelerate_dense.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdlib>
#include <numbers>
#include <optional>
#include <scaluq/gate/gate_factory.hpp>
#include <string>
#include <vector>

#include "../test_environment.hpp"

namespace {
using namespace scaluq;
constexpr auto precision = Precision::F32;
constexpr auto host = ExecutionSpace::Host;
using Batch = StateVectorBatched<precision, host>;

ComplexMatrix dense_matrix() {
    ComplexMatrix matrix(256, 256);
    for (std::size_t row = 0; row < 256; ++row) {
        for (std::size_t col = 0; col < 256; ++col) {
            matrix(row, col) =
                std::polar(1. / 16, 2 * std::numbers::pi * row * col / 256 + .13 * col);
        }
    }
    return matrix;
}

double max_error(const Batch& first, const Batch& second) {
    const auto a = first.get_amplitudes();
    const auto b = second.get_amplitudes();
    double result = 0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        for (std::size_t j = 0; j < a[i].size(); ++j) {
            const double error = std::abs(a[i][j] - b[i][j]);
            if (!std::isfinite(error)) return error;
            result = std::max(result, error);
        }
    }
    return result;
}

class AccelerateDenseTest : public testing::Test {
    std::optional<std::string> previous_;

    void SetUp() override {
        if (const char* value = std::getenv("SCALUQ_ACCELERATE")) previous_.emplace(value);
    }

    void TearDown() override {
        if (previous_)
            setenv("SCALUQ_ACCELERATE", previous_->c_str(), 1);
        else
            unsetenv("SCALUQ_ACCELERATE");
    }
};

TEST_F(AccelerateDenseTest, ContiguousAndNoncontiguousTargetsAcrossTiles) {
    const auto matrix = dense_matrix();
    const auto host_matrix =
        internal::convert_external_matrix_to_internal_matrix<precision, host>(matrix);
    // 273 states on a 10-qubit register supply 1092 rows for an 8-qubit gate.
    const auto input = Batch::Haar_random_state(273, 10, false, 42);
    for (const auto& targets : {std::vector<std::uint64_t>{0, 1, 2, 3, 4, 5, 6, 7},
                                std::vector<std::uint64_t>{0, 1, 2, 3, 5, 6, 7, 8}}) {
        const auto mask = internal::vector_to_mask(targets);
        const auto gate = gate::DenseMatrix<precision, host>(targets, matrix);
        auto expected = input.copy();
        auto accelerated = input.copy();
        auto dispatched = input.copy();
        ASSERT_EQ(setenv("SCALUQ_ACCELERATE", "0", 1), 0);
        gate->update_quantum_state(expected);
        ASSERT_EQ(unsetenv("SCALUQ_ACCELERATE"), 0);
        ASSERT_TRUE(internal::try_apply_accelerate_dense(mask, host_matrix, accelerated));
        EXPECT_LE(max_error(expected, accelerated), 2e-6);
        gate->update_quantum_state(dispatched);
        EXPECT_EQ(max_error(accelerated, dispatched), 0.);
    }
}

TEST_F(AccelerateDenseTest, UnsupportedShapeAndControlledGateUseExistingCpuPath) {
    const std::vector<std::uint64_t> targets{0, 1, 2, 3, 5, 6, 7, 8};
    const auto matrix = dense_matrix();
    const auto host_matrix =
        internal::convert_external_matrix_to_internal_matrix<precision, host>(matrix);
    const auto mask = internal::vector_to_mask(targets);
    auto small = Batch::Haar_random_state(1, 10, false, 42);
    const auto original = small.copy();
    ASSERT_EQ(unsetenv("SCALUQ_ACCELERATE"), 0);
    EXPECT_FALSE(internal::try_apply_accelerate_dense(mask, host_matrix, small));
    EXPECT_EQ(max_error(original, small), 0.);

    const std::vector<std::uint64_t> strided_targets{0, 1, 2, 4, 5, 6};
    const auto small_matrix = internal::convert_external_matrix_to_internal_matrix<precision, host>(
        matrix.topLeftCorner(64, 64));
    auto wide_batch = Batch::Haar_random_state(257, 8, false, 42);
    const auto unchanged = wide_batch.copy();
    EXPECT_FALSE(internal::try_apply_accelerate_dense(
        internal::vector_to_mask(strided_targets), small_matrix, wide_batch));
    EXPECT_EQ(max_error(unchanged, wide_batch), 0.);

    const auto controlled = gate::DenseMatrix<precision, host>(targets, matrix, {9}, {0});
    auto expected = Batch::Haar_random_state(256, 10, false, 42);
    auto dispatched = expected.copy();
    ASSERT_EQ(setenv("SCALUQ_ACCELERATE", "0", 1), 0);
    controlled->update_quantum_state(expected);
    ASSERT_EQ(unsetenv("SCALUQ_ACCELERATE"), 0);
    controlled->update_quantum_state(dispatched);
    EXPECT_EQ(max_error(expected, dispatched), 0.);
}
}  // namespace
