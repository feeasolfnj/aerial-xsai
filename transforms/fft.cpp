/* SPDX-License-Identifier: Apache-2.0
 * CPU dispatch for the Aerial-derived FP32 radix-2/Bluestein and OFDM stages
 * in the existing aerial-vortex-fft/kernel.cpp implementation.
 */
#include "fft.h"
#include "args.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <initializer_list>
#include <numbers>

#define DECLARE(n) void fft_stage_##n(FftArg &, unsigned);
DECLARE(3) DECLARE(4) DECLARE(5) DECLARE(6) DECLARE(7) DECLARE(8)
DECLARE(9) DECLARE(10) DECLARE(11) DECLARE(12)
#undef DECLARE

namespace aerial {
namespace {

void dispatch(void (*stage)(FftArg &, unsigned), unsigned count,
              std::initializer_list<const void *> buffers,
              std::initializer_list<uint32_t> values, float scale = 1)
{
    FftArg args{};
    unsigned i = 0;
    for (const void *buffer : buffers)
        args.p[i++] = reinterpret_cast<uintptr_t>(buffer);
    std::copy(values.begin(), values.end(), args.v);
    args.f[0] = scale;
    stage(args, count);
}

void check_n(unsigned n)
{
    if (!std::has_single_bit(n) || n < 128 || n > 8192)
        throw std::invalid_argument("FFT width must be a power of two from 128 to 8192");
}

struct Plan {
    std::vector<IQ> twiddle;
    std::vector<uint32_t> reverse;
    explicit Plan(unsigned n) : twiddle(n / 2), reverse(n)
    {
        check_n(n);
        const double step = -2 * std::numbers::pi / n;
        for (unsigned j = 0; j < twiddle.size(); ++j) {
            const double angle = step * j;
            twiddle[j] = {float(std::cos(angle)), float(std::sin(angle))};
        }
        for (unsigned j = 1; j < n; ++j)
            reverse[j] = (reverse[j >> 1] >> 1) | ((j & 1u) * (n / 2));
    }
};

float normalization(unsigned n, bool inverse, Normalize mode)
{
    if (mode == Normalize::Unitary)
        return 1.0f / std::sqrt(float(n));
    if (mode == Normalize::Backward && inverse)
        return 1.0f / n;
    return 1.0f;
}

std::vector<IQ> fft_plan(const std::vector<IQ> &input, const Plan &plan,
                         bool inverse, Normalize mode)
{
    const unsigned n = plan.reverse.size();
    const unsigned batch = input.size() / n;
    const unsigned tile = std::min(n, 256u);
    std::vector<IQ> tmp(input.size()), output(input.size());
    dispatch(fft_stage_3, batch * (n / tile),
             {input.data(), plan.twiddle.data(), plan.reverse.data(), tmp.data()}, {n, batch, inverse});
    for (unsigned width = tile * 2; width <= n; width *= 2)
        dispatch(fft_stage_4, batch * n / 2, {tmp.data(), plan.twiddle.data()}, {n, batch, inverse, width});
    dispatch(fft_stage_5, batch * n, {tmp.data(), output.data()}, {n, batch}, normalization(n, inverse, mode));
    return output;
}

struct PrefixPlan {
    std::vector<uint32_t> offset;
    unsigned total = 0;
    unsigned lo;
    PrefixPlan(unsigned n, unsigned active, const std::vector<uint32_t> &prefix)
        : lo(active <= n ? (n - active) / 2 : 0)
    {
        check_n(n);
        if (!active || active > n || prefix.empty() || prefix.size() > 14)
            throw std::invalid_argument("Invalid OFDM geometry");
        for (const unsigned size : prefix) {
            if (size > n)
                throw std::invalid_argument("Cyclic prefix longer than FFT");
            offset.push_back(total);
            total += n + size;
        }
    }
};

}

std::vector<IQ> fft(const std::vector<IQ> &input, unsigned n, bool inverse, Normalize mode)
{
    check_n(n);
    if (input.empty() || input.size() % n)
        throw std::invalid_argument("FFT input must contain whole symbols");
    return fft_plan(input, Plan(n), inverse, mode);
}

std::vector<IQ> dft(const std::vector<IQ> &input, bool inverse)
{
    if (input.empty() || input.size() > 4096)
        throw std::invalid_argument("Bluestein supports lengths from 1 to 4096");
    const unsigned n = input.size();
    const unsigned m = std::max(128u, std::bit_ceil(2 * n - 1));
    const Plan plan(m);
    std::vector<IQ> chirp(n), chirp_kernel(m), padded(m), output(n);
    const double angle_scale = (inverse ? 1 : -1) * std::numbers::pi / n;
    for (unsigned j = 0; j < n; ++j) {
        const double angle = angle_scale * ((j * j) % (2 * n));
        chirp[j] = {float(std::cos(angle)), float(std::sin(angle))};
        chirp_kernel[j] = {chirp[j].r, -chirp[j].i};
        if (j)
            chirp_kernel[m - j] = chirp_kernel[j];
    }
    dispatch(fft_stage_10, m, {input.data(), chirp.data(), padded.data()}, {m, n, 1});
    auto filter = fft_plan(chirp_kernel, plan, false, Normalize::None);
    auto spectrum = fft_plan(padded, plan, false, Normalize::None);
    dispatch(fft_stage_11, m, {spectrum.data(), filter.data()}, {m, 1});
    auto convolved = fft_plan(spectrum, plan, true, Normalize::Backward);
    dispatch(fft_stage_12, n, {convolved.data(), chirp.data(), output.data()}, {m, n, 1},
             normalization(n, inverse, Normalize::Unitary));
    return output;
}

std::vector<IQ> ofdm_tx(const std::vector<IQ> &grid, unsigned n, unsigned active,
                        const std::vector<uint32_t> &prefix)
{
    const PrefixPlan plan(n, active, prefix);
    const unsigned symbols = prefix.size();
    if (grid.size() != symbols * active)
        throw std::invalid_argument("Incorrect OFDM grid size");
    std::vector<IQ> full(symbols * n), wave(plan.total);
    dispatch(fft_stage_6, symbols * n, {grid.data(), full.data()}, {n, symbols, active, plan.lo});
    auto time = fft(full, n, true, Normalize::Unitary);
    dispatch(fft_stage_7, symbols, {time.data(), prefix.data(), plan.offset.data(), wave.data()}, {n});
    return wave;
}

std::vector<IQ> ofdm_rx(const std::vector<IQ> &wave, unsigned n, unsigned active,
                        const std::vector<uint32_t> &prefix)
{
    const PrefixPlan plan(n, active, prefix);
    const unsigned symbols = prefix.size();
    if (wave.size() != plan.total)
        throw std::invalid_argument("Incorrect OFDM waveform size");
    std::vector<IQ> full(symbols * n), grid(symbols * active);
    dispatch(fft_stage_8, symbols, {wave.data(), prefix.data(), plan.offset.data(), full.data()}, {n});
    auto spectrum = fft(full, n, false, Normalize::Unitary);
    dispatch(fft_stage_9, symbols * active, {spectrum.data(), grid.data()}, {n, symbols, active, plan.lo});
    return grid;
}

}
