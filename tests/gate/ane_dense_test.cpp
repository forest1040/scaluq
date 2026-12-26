#include "../../src/gate/ane_dense.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <ane/ane.hpp>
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

// Noncontiguous targets exercise gathering and scattering within each state.
const std::vector<std::uint64_t> targets{0, 1, 2, 3, 5, 6, 7, 8};

ComplexMatrix dense_matrix(double phase) {
    ComplexMatrix matrix(256, 256);
    for (std::size_t i = 0; i < 256; ++i) {
        for (std::size_t j = 0; j < 256; ++j) {
            matrix(i, j) = std::polar(1. / 16, 2 * std::numbers::pi * i * j / 256 + phase * j);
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

class AneDenseTest : public testing::Test {
    std::optional<std::string> previous_;

    void SetUp() override {
        if (const char* value = std::getenv("SCALUQ_ANE")) previous_.emplace(value);
    }

    void TearDown() override {
        if (previous_)
            setenv("SCALUQ_ANE", previous_->c_str(), 1);
        else
            unsetenv("SCALUQ_ANE");
    }
};

TEST_F(AneDenseTest, UnsupportedShapesAndControlledGatesUseCpu) {
    const auto matrix = dense_matrix(.13);
    const auto gate = gate::DenseMatrix<precision, host>(targets, matrix);
    const auto controlled_gate = gate::DenseMatrix<precision, host>(targets, matrix, {9}, {0});
    const auto large_coefficient = gate::DenseMatrix<precision, host>(targets, 32. * matrix);
    const auto small = Batch::Haar_random_state(128, 10, false, 42);
    const auto eligible = Batch::Haar_random_state(256, 10, false, 42);
    auto large_amplitude = Batch(256, 10);
    large_amplitude.multiply_coef(2.);
    const auto check = [](const Gate<precision>& op, const Batch& input) {
        auto cpu = input.copy();
        auto candidate = input.copy();
        ASSERT_EQ(unsetenv("SCALUQ_ANE"), 0);
        op->update_quantum_state(cpu);
        ASSERT_EQ(setenv("SCALUQ_ANE", "1", 1), 0);
        op->update_quantum_state(candidate);
        EXPECT_EQ(max_error(cpu, candidate), 0.);
    };
    check(gate, small);
    check(controlled_gate, eligible);
    check(large_coefficient, eligible);
    check(gate, large_amplitude);
}

TEST_F(AneDenseTest, RecoversFromSessionFailureAndUpdatesCachedMatrix) {
    // Reserve the same model to force a session error before any amplitudes are modified.
    std::optional<ane::session> occupied;
    try {
        occupied.emplace(ane_matmul{1024, 512, 512, 0, 0}, ane::binary_point(20));
    } catch (const ane::error& error) {
        GTEST_SKIP() << "ANE session unavailable: " << error.what();
    }

    const auto matrix = dense_matrix(.13);
    const auto gate = gate::DenseMatrix<precision, host>(targets, matrix);
    const auto input = Batch::Haar_random_state(256, 10, false, 42);
    auto cpu = input.copy();
    auto candidate = input.copy();
    ASSERT_EQ(unsetenv("SCALUQ_ANE"), 0);
    gate->update_quantum_state(cpu);
    ASSERT_EQ(setenv("SCALUQ_ANE", "1", 1), 0);
    gate->update_quantum_state(candidate);
    ASSERT_EQ(max_error(cpu, candidate), 0.);
    occupied.reset();

    const auto host_matrix =
        internal::convert_external_matrix_to_internal_matrix<precision, host>(matrix);
    const auto mask = internal::vector_to_mask(targets);
    auto offloaded = input.copy();
    ASSERT_TRUE(internal::try_apply_ane_dense(mask, host_matrix, offloaded));
    EXPECT_LT(max_error(cpu, offloaded), .001);
    candidate.load(input);
    gate->update_quantum_state(candidate);
    EXPECT_EQ(max_error(offloaded, candidate), 0.);

    const auto changed = gate::DenseMatrix<precision, host>(targets, dense_matrix(-.11));
    ASSERT_EQ(unsetenv("SCALUQ_ANE"), 0);
    cpu.load(input);
    changed->update_quantum_state(cpu);
    ASSERT_EQ(setenv("SCALUQ_ANE", "1", 1), 0);
    candidate.load(input);
    changed->update_quantum_state(candidate);
    const auto error = max_error(cpu, candidate);
    EXPECT_GT(error, 1e-6);
    EXPECT_LT(error, .001);

    // 160 states on this partial register are exactly 640 rows, the lower dispatch boundary.
    auto lower_boundary = Batch::Haar_random_state(160, 10, false, 42);
    ASSERT_TRUE(internal::try_apply_ane_dense(mask, host_matrix, lower_boundary));
}
}  // namespace
