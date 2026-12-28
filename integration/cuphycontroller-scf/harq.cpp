/* SPDX-License-Identifier: Apache-2.0 */
#include "harq.hpp"
#include "gold.hpp"
#include "dci-tables.hpp"
#define AERIAL_CONTROL_EXTERNAL_IQ
#include "../../kernels/control/args.h"
#undef AERIAL_CONTROL_EXTERNAL_IQ

#include <bit>
#include <cmath>
#include <stdexcept>

void pdcch_stage_0(Arg &, unsigned);
void pdcch_stage_1(Arg &, unsigned);

namespace aerial::offline::harq {
namespace {
template<size_t N>
constexpr auto as_iq(const std::array<uint32_t, N> &words)
{
    std::array<IQ, N / 2> samples{};
    for (unsigned i = 0; i < samples.size(); ++i)
        samples[i] = {std::bit_cast<float>(words[2 * i]), std::bit_cast<float>(words[2 * i + 1])};
    return samples;
}

constexpr auto Base = as_iq(dci_tables::pucch_base);
constexpr auto Phase = as_iq(dci_tables::pucch_phase);
constexpr unsigned Group = HoppingId % 30;

unsigned gold_byte(unsigned seed, unsigned first_bit)
{
    Gold gold(seed);
    for (unsigned i = 0; i < first_bit; ++i)
        gold.next();
    unsigned shift = 0;
    for (unsigned bit = 0; bit < 8; ++bit)
        shift |= gold.next() << bit;
    return shift;
}

unsigned common_shift(SlotId at, unsigned hopping_id = HoppingId, unsigned symbol = Symbol)
{
    return gold_byte(hopping_id, 8 * (14 * at.slot + symbol));
}

IQ format0_tone(unsigned group, unsigned shift, unsigned k)
{
    const auto x = Base[12 * group + k];
    const auto y = Phase[12 * shift + k];
    return {x.r * y.r - x.i * y.i, x.r * y.i + x.i * y.r};
}

float unpack_half(uint16_t bits)
{
    const int exp = (bits >> 10) & 31;
    const unsigned mantissa = bits & 1023;
    const float mag = exp ? std::ldexp(float(1024 + mantissa), exp - 25) : std::ldexp(float(mantissa), -24);
    return bits & 0x8000 ? -mag : mag;
}

uint64_t addr(const void *p) { return reinterpret_cast<uintptr_t>(p); }

Feedback detect_format0(const IQ *samples, unsigned symbols, unsigned antennas, unsigned group,
                        unsigned second_group, unsigned initial, unsigned shift, unsigned second_shift)
{
    std::array<float, 24> energy;
    std::array<float, 2> power;
    Arg arg{};
    arg.v[0] = symbols; arg.v[1] = antennas; arg.v[2] = group; arg.v[3] = second_group;
    arg.p[0] = addr(samples); arg.p[1] = addr(Base.data()); arg.p[2] = addr(Phase.data());
    arg.p[3] = addr(energy.data()); arg.p[4] = addr(power.data());
    pdcch_stage_0(arg, 12 * symbols);
    std::array<uint32_t, 6> bits;
    std::array<float, 4> metrics;
    arg.v[2] = 1; arg.v[3] = 0; arg.v[4] = initial; arg.v[5] = shift; arg.v[6] = second_shift;
    arg.p[0] = addr(energy.data()); arg.p[1] = addr(power.data()); arg.p[2] = addr(bits.data());
    arg.p[3] = addr(metrics.data()); arg.f[0] = 1.f;
    pdcch_stage_1(arg, 1);
    return bits[0] ? (bits[1] ? Feedback::ack : Feedback::nack) : Feedback::dtx;
}
}

std::vector<IQ> transmit(SlotId at, Feedback feedback)
{
    std::vector<IQ> grid(NS * F);
    const unsigned shift = (common_shift(at) + InitialShift + (feedback == Feedback::ack ? 6 : 0)) % 12;
    for (unsigned k = 0; k < 12; ++k)
        grid[Symbol * F + 12 * Prb + k] = format0_tone(Group, shift, k);
    return ofdm_tx(grid, UlFft, F, cyclic_prefix(UlFft));
}

Feedback receive(SlotId at, const UlIq &iq)
{
    std::array<IQ, 12 * NR> samples;
    for (unsigned a = 0; a < NR; ++a)
        for (unsigned k = 0; k < 12; ++k) {
            const uint32_t v = iq[(a * NS + Symbol) * F + 12 * Prb + k];
            samples[12 * a + k] = {unpack_half(v), unpack_half(v >> 16)};
        }
    return detect_format0(samples.data(), 1, NR, Group, Group, InitialShift, common_shift(at), 0);
}

Feedback transceive_format0(SlotId at, const Format0Grant &grant, Feedback feedback)
{
    const auto [start, size, prb, second_prb, first_symbol, symbols,
                hop, group_hop, hopping_id, initial] = grant;
    if (at.slot >= 20 || !size || start >= 275 || size > 275 - start || prb >= size
        || !symbols || symbols > 2 || first_symbol >= 14 || symbols > 14 - first_symbol
        || hop > 1 || (hop && (symbols != 2 || second_prb >= size)) || group_hop > 1
        || hopping_id > 1023 || initial >= 12 || feedback > Feedback::dtx)
        throw std::invalid_argument("Invalid PUCCH format 0 HARQ grant");

    constexpr unsigned tones = 12;
    const unsigned active = (start + size) * tones;
    const unsigned fft = std::bit_ceil(active);
    const auto slot_prefix = cyclic_prefix(fft);
    const std::vector<uint32_t> prefix(slot_prefix.begin() + first_symbol,
                                       slot_prefix.begin() + first_symbol + symbols);
    std::array<unsigned, 2> group{}, common{}, offset{};
    std::vector<IQ> grid(symbols * active);
    for (unsigned s = 0; s < symbols; ++s) {
        const unsigned second = hop && s;
        group[s] = (hopping_id % 30 +
                    (group_hop ? gold_byte(hopping_id / 30, 16 * at.slot + 8 * second) : 0)) % 30;
        common[s] = common_shift(at, hopping_id, first_symbol + s);
        offset[s] = s * active + tones * (start + (second ? second_prb : prb));
        if (feedback != Feedback::dtx) {
            const unsigned shift = (initial + common[s] + (feedback == Feedback::ack ? 6 : 0)) % tones;
            for (unsigned k = 0; k < tones; ++k)
                grid[offset[s] + k] = format0_tone(group[s], shift, k);
        }
    }
    const auto wave = ofdm_tx(grid, fft, active, prefix);
    const auto received = ofdm_rx(wave, fft, active, prefix);
    std::array<IQ, 2 * tones> samples{};
    FronthaulIq ru;
    for (unsigned s = 0; s < symbols; ++s) {
        const unsigned rb = start + (hop && s ? second_prb : prb);
        const auto packet_grid = ru.transfer(IqDirection::uplink, at.frame, at.slot, 0, first_symbol + s, 1,
                                             rb, std::span(received).subspan(offset[s], tones));
        std::copy(packet_grid.begin(), packet_grid.end(), samples.begin() + s * tones);
    }
    std::printf("SCF_FH_IQ sfn=%u slot=%u direction=ul packets=%llu\n", at.frame, at.slot,
                static_cast<unsigned long long>(ru.packets(IqDirection::uplink)));
    return detect_format0(samples.data(), symbols, 1, group[0], group[1],
                          initial, common[0], common[1]);
}
} // namespace aerial::offline::harq
