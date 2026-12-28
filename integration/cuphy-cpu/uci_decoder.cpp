/* SPDX-License-Identifier: Apache-2.0 */
#include "uci_decoder.hpp"
#include "pucch_tables.hpp"
#include "../../kernels/control/launch.hpp"

#include <array>
#include <bit>
#include <numeric>
#include <utility>

namespace {
struct PolarSize {
    unsigned blocks, payload, coded, crc, n, pc;
};

PolarSize polar_size(unsigned payload, unsigned coded)
{
    const unsigned blocks = (payload >= 360 && coded >= 1088) || payload >= 1013 ? 2 : 1;
    const unsigned a = (payload + blocks - 1) / blocks, e = coded / blocks;
    const unsigned crc = payload <= 19 ? 6 : 11, k = a + crc;
    const unsigned ntemp = std::bit_width(e - 1) - 1, power = 1u << ntemp;
    const unsigned n1 = (8 * e <= 9 * power && 16 * k <= 9 * e) ? ntemp : ntemp + 1;
    const unsigned n2 = std::bit_width(k * 8 - 1);
    const unsigned n = 1u << std::max(5u, std::min({n1, n2, 10u}));
    return {blocks, a, e, crc, n, k >= 18 && k <= 25 ? 3u : 0u};
}

void polar_decode(std::span<const float> llr, unsigned payload, unsigned list, UciDecodeResult &result)
{
    const auto [blocks, a, e, crc, n, pc] = polar_size(payload, llr.size());
    const unsigned k = a + crc, bs = n / 32;
    const bool puncture = e < n && 16 * k <= 7 * e;
    const bool weighted_pc = pc && e - k + 3 > 192;
    std::array<std::pair<int, int>, 3> forbidden{{{1, 0}, {1, 0}, {1, 0}}};
    if (e < n) {
        const int b = bs, nb = (n - e) / bs, rem = (n - e) % bs;
        if (puncture) {
            const auto &f = pucch_tables::forward;
            forbidden[0] = {b * (f[0][nb] - 1), b * f[1][nb] - 1};
            forbidden[1] = {b * (f[2][nb] - 1), b * (f[3][nb] - 1) - 1 + rem};
            const unsigned q = 3 * n / 4;
            const unsigned limit = e >= q ? (2 * q - e + 1) / 2 : (3 * q - e + 3) / 4;
            forbidden[2] = {0, int(limit) - 1};
        } else {
            const auto &f = pucch_tables::backward;
            forbidden[0] = {b * (f[0][nb] - 1), b * f[1][nb] - 1};
            forbidden[1] = {b * f[2][nb] - rem, b * f[3][nb] - 1};
        }
    }
    std::vector<unsigned> best;
    const auto *reliability = pucch_tables::reliability[std::countr_zero(n) - 5];
    for (unsigned i = n; i && best.size() < k + pc; --i) {
        const int x = reliability[i - 1];
        if (std::none_of(forbidden.begin(), forbidden.end(), [x](auto range) { return range.first <= x && x <= range.second; }))
            best.push_back(x);
    }
    if (best.size() != k + pc)
        throw std::runtime_error("Insufficient Polar reliability positions");
    std::vector<uint8_t> types(n);
    for (unsigned i = 0; i < best.size(); ++i)
        types[best[i]] = i >= k + weighted_pc ? 2 : 1;
    if (weighted_pc) {
        const auto pos = std::min_element(best.begin() + 3, best.begin() + k, [](unsigned x, unsigned y) {
            return std::popcount(x) < std::popcount(y);
        });
        types[*pos] = 2;
    }
    constexpr unsigned permutation[]{0,1,2,4,3,5,6,7,8,16,9,17,10,18,11,19,
                                     12,20,13,21,14,22,15,23,24,25,26,28,27,29,30,31};
    auto permutation_at = [&](unsigned i) { return permutation[i / bs] * bs + i % bs; };
    std::vector<float> init(n);
    if (e < n && !puncture)
        for (unsigned i = e; i < n; ++i)
            init[permutation_at(i)] = 1000.f;

    unsigned side = 1;
    while (side * (side + 1) / 2 < e)
        ++side;
    std::vector<unsigned> mapped;
    for (unsigned col = 0; col < side; ++col) {
        unsigned base = 0;
        for (unsigned row = 0; row < side - col; ++row) {
            const unsigned j = base + col;
            if (j < e)
                mapped.push_back(permutation_at((j + (puncture ? n - e : 0)) % n));
            base += side - row;
        }
    }
    if (mapped.size() != e)
        throw std::runtime_error("Invalid Polar triangular interleaver");
    std::vector<unsigned> offsets(n + 1), indices(e);
    for (auto i : mapped)
        ++offsets[i + 1];
    std::partial_sum(offsets.begin(), offsets.end(), offsets.begin());
    auto position = offsets;
    for (unsigned i = 0; i < e; ++i)
        indices[position[mapped[i]]++] = i;

    const unsigned polynomial = crc == 6 ? 0x21 : 0x621;
    std::vector<float> channel(blocks * n), alpha(blocks * 4 * list * n), stats(blocks * 3);
    std::vector<uint8_t> beta(blocks * 4 * list * n), paths(blocks * 2 * list * n), bits(blocks * a);
    control_stage(9, blocks * n, {llr.data(), offsets.data(), indices.data(), init.data(), channel.data()},
                {blocks, n, a, e, list, crc, polynomial});
    control_stage(10, blocks, {channel.data(), types.data(), alpha.data(), beta.data(), paths.data(), bits.data(), stats.data()},
                {blocks, n, a, e, list, crc, polynomial});
    result.crc_ok = true;
    for (unsigned i = 0; i < blocks; ++i)
        result.crc_ok = result.crc_ok && stats[i * 3] == 1;
    if (bits.size() != payload)
        bits.erase(bits.begin());
    result.bits = std::move(bits);
}

} // namespace

bool uci_code_supported(unsigned payload, unsigned coded)
{
    if (!payload || payload > 1706 || payload > coded)
        return false;
    if (payload <= 11)
        return true;
    const auto size = polar_size(payload, coded);
    return coded % size.blocks == 0 && size.payload + size.crc + size.pc <= std::min(size.n, size.coded);
}

UciDecodeResult decode_uci(std::span<const float> llr, unsigned payload, unsigned list,
                           unsigned modulation, std::span<const uint32_t> rm)
{
    if (!uci_code_supported(payload, llr.size()) || (payload > 11 && !list)
        || (payload >= 3 && payload <= 11 && rm.size() < (1u << payload)))
        throw std::invalid_argument("Unsupported UCI code");
    UciDecodeResult out;
    if (payload > 11) {
        polar_decode(llr, payload, list, out);
        return out;
    }
    const unsigned coded = llr.size();
    uint32_t word;
    float confidence;
    if (payload <= 2) {
        control_stage(25, 1, {llr.data(), &word, &confidence}, {1, coded, payload, modulation});
    } else {
        std::array<float, 32> recovered;
        std::vector<float> metrics(1u << payload);
        control_stage(22, 32, {llr.data(), recovered.data()}, {1, coded, payload});
        control_stage(23, metrics.size(), {recovered.data(), rm.data(), metrics.data()}, {1, coded, payload});
        control_stage(24, 1, {metrics.data(), &word, &confidence}, {1, coded, payload});
    }
    for (unsigned i = 0; i < payload; ++i)
        out.bits.push_back((word >> i) & 1u);
    out.crc_ok = true;
    return out;
}
