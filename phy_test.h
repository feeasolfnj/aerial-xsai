/* SPDX-License-Identifier: Apache-2.0 */
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <stdexcept>
#include <vector>

#ifndef AERIAL_PHY_EXTERNAL_IQ
struct IQ { float r, i; };
#endif
static_assert(sizeof(IQ) == 8);

class Fixture {
public:
    explicit Fixture(const char *path) : file(path, std::ios::binary)
    {
        if (!file)
            throw std::runtime_error("Unable to open test vector");
    }

    template<class T> std::vector<T> read(std::size_t count)
    {
        std::vector<T> value(count);
        if (count && !file.read(reinterpret_cast<char *>(value.data()), count * sizeof(T)))
            throw std::runtime_error("Truncated test vector");
        return value;
    }

    void finish()
    {
        if (file.peek() != std::char_traits<char>::eof())
            throw std::runtime_error("Unexpected data at end of test vector");
    }

private:
    std::ifstream file;
};

inline double magnitude(IQ value) { return std::hypot(value.r, value.i); }
inline double magnitude_squared(IQ value) { return double(value.r) * value.r + double(value.i) * value.i; }
inline double magnitude_squared(float value) { return double(value) * value; }
inline IQ difference(IQ a, IQ b) { return {a.r - b.r, a.i - b.i}; }
inline float difference(float a, float b) { return a - b; }

template<class T>
double relative_error(const std::vector<T> &output, const std::vector<T> &reference)
{
    if (output.size() != reference.size() || output.empty())
        throw std::runtime_error("Mismatched output size");
    double maximum = 0, scale = 0;
    for (std::size_t i = 0; i < output.size(); ++i) {
        const double error = magnitude_squared(difference(output[i], reference[i]));
        const double expected = magnitude_squared(reference[i]);
        if (!std::isfinite(error) || !std::isfinite(expected))
            throw std::runtime_error("Non-finite output or reference");
        maximum = std::max(maximum, error);
        scale = std::max(scale, expected);
    }
    return std::sqrt(maximum / std::max(scale, 1e-24));
}
