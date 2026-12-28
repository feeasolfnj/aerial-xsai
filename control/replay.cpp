/* SPDX-License-Identifier: Apache-2.0 */
#include "args.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <stdexcept>
#include <unordered_map>
#include <vector>

extern "C" int xsai_control_launch(unsigned, Arg *, unsigned, unsigned);

namespace {
using Bytes = std::vector<std::uint8_t>;

void read(std::istream &in, void *data, size_t size)
{
    if (!in.read(static_cast<char *>(data), size))
        throw std::runtime_error("truncated control replay fixture");
}

uint32_t word(std::istream &in)
{
    uint32_t value;
    read(in, &value, sizeof(value));
    return value;
}

bool floating_point_equal(const Bytes &output, const Bytes &ref, unsigned kind)
{
    if (output.size() % sizeof(float) || kind > 2)
        return false;
    for (size_t i = 0; i < output.size(); i += sizeof(float)) {
        // PRACH PDP records contain two floats followed by an integer delay.
        if (kind == 2 && i % sizeof(Pdp) == 2 * sizeof(float)) {
            if (std::memcmp(output.data() + i, ref.data() + i, sizeof(float)))
                return false;
            continue;
        }
        float a, b;
        std::memcpy(&a, output.data() + i, sizeof(a));
        std::memcpy(&b, ref.data() + i, sizeof(b));
        if (a != b && !(std::isfinite(a) && std::isfinite(b)
                        && std::abs(a - b) <= 0.000002f + 0.00003f * std::abs(b)))
            return false;
    }
    return true;
}

void replay(const char *file)
{
    std::ifstream input(file, std::ios::binary);
    std::array<char, 8> magic;
    read(input, magic.data(), magic.size());
    if (std::memcmp(magic.data(), "XSAICTL1", magic.size()))
        throw std::runtime_error("invalid control replay version");
    std::unordered_map<uint32_t, Bytes> buffers;
    std::array<unsigned, 32> stages{};
    unsigned launches = 0, checks = 0;
    while (const auto action = word(input)) {
        switch (action) {
        case 1: {
            const auto id = word(input);
            const auto bytes = word(input);
            if (!bytes || bytes > 64 * 1024 * 1024 || !buffers.try_emplace(id, bytes).second)
                throw std::runtime_error("invalid control buffer allocation");
            break;
        }
        case 2: {
            auto &b = buffers.at(word(input));
            read(input, b.data(), b.size());
            break;
        }
        case 3: {
            const auto stage = word(input);
            const auto work = word(input);
            const auto local = word(input);
            const auto count = word(input);
            Arg arg{};
            if (count > std::size(arg.p))
                throw std::runtime_error("invalid control argument count");
            for (unsigned i = 0; i < count; ++i)
                arg.p[i] = reinterpret_cast<uintptr_t>(buffers.at(word(input)).data());
            read(input, arg.v, sizeof(arg.v));
            read(input, arg.f, sizeof(arg.f));
            if (xsai_control_launch(stage, &arg, work, local))
                throw std::runtime_error("invalid control stage dispatch");
            ++stages[stage];
            ++launches;
            break;
        }
        case 4: {
            const auto id = word(input);
            const auto kind = word(input);
            const auto &b = buffers.at(id);
            Bytes ref(b.size());
            read(input, ref.data(), ref.size());
            if (kind ? !floating_point_equal(b, ref, kind) : b != ref)
                throw std::runtime_error("control result mismatch for buffer " + std::to_string(id));
            ++checks;
            break;
        }
        case 5:
            if (!buffers.erase(word(input)))
                throw std::runtime_error("free of nonexistent control buffer");
            break;
        default:
            throw std::runtime_error("unknown control replay operation");
        }
    }
    if (!buffers.empty() || input.peek() != EOF || !checks || !launches)
        throw std::runtime_error("incomplete control replay");
    std::printf("XSAI_CONTROL_REPLAY_PASS launches=%u comparisons=%u stages=%zu fixture=%s\n",
                launches, checks, std::count_if(stages.begin(), stages.end(), [](unsigned count) { return count != 0; }), file);
}
} // namespace

int main(int argc, char **argv)
{
    if (argc < 2) {
        std::fprintf(stderr, "Usage: %s CONTROL_REPLAY [CONTROL_REPLAY ...]\n", argv[0]);
        return 2;
    }
    try {
        for (int i = 1; i < argc; ++i)
            replay(argv[i]);
        return 0;
    } catch (const std::exception &error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
