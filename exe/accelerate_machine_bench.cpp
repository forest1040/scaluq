#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <numbers>
#include <scaluq/gate/gate_factory.hpp>
#include <stdexcept>
#include <vector>

namespace {
using namespace scaluq;
constexpr auto precision = Precision::F32;
constexpr auto space = ExecutionSpace::Host;
using Batch = StateVectorBatched<precision, space>;
using Clock = std::chrono::steady_clock;

void select_accelerate(bool enabled) {
    const int result =
        enabled ? unsetenv("SCALUQ_ACCELERATE") : setenv("SCALUQ_ACCELERATE", "0", 1);
    if (result) throw std::runtime_error("could not set SCALUQ_ACCELERATE");
}

ComplexMatrix fourier(int targets) {
    const auto dim = 1 << targets;
    ComplexMatrix matrix(dim, dim);
    for (int i = 0; i < dim; ++i) {
        for (int j = 0; j < dim; ++j) {
            matrix(i, j) =
                std::polar(1 / std::sqrt(dim), 2 * std::numbers::pi * i * j / dim + .13 * j);
        }
    }
    return matrix;
}

struct Timing {
    double median, p95;
};

Timing measure(const Gate<precision>& gate, const Batch& initial, Batch& state, bool accelerate) {
    select_accelerate(accelerate);
    std::vector<double> times;
    for (int i = -4; i < 15; ++i) {
        state.load(initial);
        synchronize();
        const auto start = Clock::now();
        gate->update_quantum_state(state);
        synchronize();
        if (i >= 0)
            times.push_back(
                std::chrono::duration<double, std::micro>(Clock::now() - start).count());
    }
    std::ranges::sort(times);
    return {times[times.size() / 2], times[(times.size() * 95 - 1) / 100]};
}

double max_error(const Batch& a, const Batch& b) {
    double error = 0;
    for (std::size_t batch = 0; batch < a.batch_size(); ++batch) {
        for (std::size_t i = 0; i < a.dim(); ++i) {
            const auto x = static_cast<StdComplex>(a.at_unsafe(batch, i));
            const auto y = static_cast<StdComplex>(b.at_unsafe(batch, i));
            const auto difference = std::abs(x - y);
            if (!std::isfinite(difference)) return std::numeric_limits<double>::infinity();
            error = std::max(error, difference);
        }
    }
    return error;
}

void benchmark() {
    std::cout << "k,strided,rows,legacy_p50_us,legacy_p95_us,auto_p50_us,auto_p95_us,max_abs\n";
    for (const int width : {6, 7, 8}) {
        const auto matrix = fourier(width);
        for (const bool strided : {false, true}) {
            std::vector<std::uint64_t> targets;
            for (int i = 0; i < (strided ? width + 2 : width); ++i) {
                if (!strided || (i != 1 && i != 4)) targets.push_back(i);
            }
            const auto operation = gate::DenseMatrix<precision, space>(targets, matrix);
            for (const int rows : {16, 64, 256, 640, 1024, 1152, 2048}) {
                const auto initial = Batch::Haar_random_state(rows / 4, width + 2, false, 42);
                auto cpu = initial.copy();
                auto selected = initial.copy();
                const bool reverse = (width + rows / 64 + strided) % 2;
                const auto first = reverse ? measure(operation, initial, selected, true)
                                           : measure(operation, initial, cpu, false);
                const auto second = reverse ? measure(operation, initial, cpu, false)
                                            : measure(operation, initial, selected, true);
                const auto [cpu_p50, cpu_p95] = reverse ? second : first;
                const auto [p50, p95] = reverse ? first : second;
                const auto error = max_error(cpu, selected);
                std::cout << width << ',' << strided << ',' << rows << ',' << cpu_p50 << ','
                          << cpu_p95 << ',' << p50 << ',' << p95 << ',' << error << std::endl;
                if (error > 2e-6) throw std::runtime_error("unexpected dense gate error");
            }
        }
    }
}
}  // namespace

int main() {
    scaluq::initialize();
    int code = 0;
    try {
        benchmark();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        code = 1;
    }
    scaluq::finalize();
    return code;
}
