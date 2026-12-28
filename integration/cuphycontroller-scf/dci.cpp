/* SPDX-License-Identifier: Apache-2.0 */
#include "dci.hpp"
#include "dci-tables.hpp"
#include "gold.hpp"
#include "harq.hpp"
#define AERIAL_CONTROL_EXTERNAL_IQ
#include "../../kernels/control/args.h"
#undef AERIAL_CONTROL_EXTERNAL_IQ
#include "../../notebook/vx_spawn2.h"

#include <algorithm>
#include <bit>
#include <cmath>

namespace aerial_link_dci_context {
CpuIndex blockIdx;
alignas(16) uint32_t cpu_local_words[512];
}

void pdcch_stage_8(Arg &, unsigned);
void pdcch_stage_14(Arg &, unsigned);
void pdcch_stage_16(Arg &, unsigned);

namespace aerial::offline::dci {
namespace {
constexpr unsigned Mother = 512, Coded = 108 * Aggregation, Prbs = 6 * Aggregation;
constexpr unsigned ReCount = Prbs * 12, GoldWords = (Coded + 31) / 32;
constexpr unsigned DlBwp = pdsch::Carrier / 12, UlBwp = RB;
constexpr unsigned DlAllocation = DlTones / 12;
constexpr std::array<unsigned, 3> K2{6, 8, 10};
constexpr unsigned riv_from_zero(unsigned bwp, unsigned len)
{
    return len - 1 <= bwp / 2 ? bwp * (len - 1) : bwp * (bwp - len + 1) + bwp - 1;
}

class Payload {
public:
    Payload() = default;
    explicit Payload(WireBits bits) : bytes(bits) {}
    WireBits bytes{};
    void append(unsigned value, unsigned width)
    {
        for (unsigned bit = width; bit > 0; --bit, ++position_)
            bytes[position_ / 8] |= ((value >> (bit - 1)) & 1u) << (7 - position_ % 8);
    }
    unsigned take(unsigned width)
    {
        unsigned value = 0;
        for (unsigned bit = 0; bit < width; ++bit, ++position_)
            value = (value << 1) | bit_at(bytes, position_);
        return value;
    }
    static unsigned bit_at(const WireBits &bits, unsigned i) { return (bits[i / 8] >> (7 - i % 8)) & 1u; }
private:
    unsigned position_ = 0;
};

uint32_t crc24c(std::span<const uint8_t> bits, bool dci)
{
    uint32_t crc = 0;
    const unsigned prefix = dci ? 24 : 0;
    for (unsigned i = 0; i < prefix + bits.size(); ++i) {
        const unsigned bit = i < prefix ? 1 : bits[i - prefix];
        const bool feedback = ((crc >> 23) ^ bit) & 1u;
        crc = ((crc << 1) & 0xffffffu) ^ (feedback ? 0xb2b117u : 0);
    }
    return crc;
}

uint32_t data_seed(uint16_t rnti) { return (uint32_t(rnti) << 16) + ScramblingId; }
uint32_t pilot_seed(SlotId at)
{
    return ((1ull << 17) * (14 * at.slot + 1) * (2 * ScramblingId + 1) + 2 * ScramblingId) & 0x7fffffffu;
}

uint64_t address(const void *p) { return reinterpret_cast<uintptr_t>(p); }

// Min-sum successive cancellation. The returned decisions are partial sums
// for the parent, while the leaf decisions are retained in the information word.
void decode_node(std::span<const float> llr, std::span<uint8_t> partial, unsigned start,
                 std::span<const uint32_t> place, std::span<uint8_t> info)
{
    if (llr.size() == 1) {
        const auto bit = place[start];
        partial[0] = bit != UINT32_MAX && llr[0] < 0;
        if (bit != UINT32_MAX)
            info[bit] = partial[0];
        return;
    }
    const auto half = llr.size() / 2;
    std::array<float, Mother / 2> work;
    auto child = std::span(work).first(half);
    for (unsigned i = 0; i < half; ++i) {
        const auto a = llr[i], b = llr[i + half];
        const auto magnitude = std::min(std::abs(a), std::abs(b));
        child[i] = (a < 0) != (b < 0) ? -magnitude : magnitude;
    }
    const auto left = partial.first(half);
    const auto right = partial.subspan(half);
    decode_node(child, left, start, place, info);
    for (unsigned i = 0; i < half; ++i)
        child[i] = llr[i + half] + (left[i] ? -llr[i] : llr[i]);
    decode_node(child, right, start + half, place, info);
    for (unsigned i = 0; i < half; ++i)
        left[i] ^= right[i];
}
} // namespace

Pdu downlink(unsigned harq, uint16_t crc_rnti, unsigned rv, unsigned ndi, unsigned k1)
{
    Payload fields;
    fields.append(1, 1);
    fields.append(riv_from_zero(DlBwp, DlAllocation), 13);
    fields.append(0, 4); // TDRA row 0, K0=0 and symbols 1..13.
    fields.append(0, 1); // Non-interleaved VRB to PRB.
    fields.append(14, 5);
    fields.append(ndi, 1);
    fields.append(rv, 2);
    fields.append(harq, 4);
    fields.append(0, 2); // DAI.
    fields.append(1, 2); // TPC.
    fields.append(0, 3); // PUCCH resource.
    fields.append(k1 - 1, 3); // Configured K1 table {1, ..., 8}.
    return {fields.bytes, crc_rnti, DlCce};
}

Pdu common_downlink(uint16_t rnti, Search search)
{
    Payload bits;
    bits.append(riv_from_zero(DlBwp, DlAllocation), 13);
    bits.append(0, 4);
    bits.append(0, 1);
    bits.append(14, 5);
    bits.append(0, 2); // SI: RV0. RA: full TB scaling.
    if (search == Search::system_information)
        bits.append(0, 1); // SIB1.
    return {bits.bytes, rnti, DlCce};
}

Pdu uplink(unsigned tdra, const UlGrant &grant, uint16_t crc_rnti)
{
    Payload fields;
    fields.append(0, 1);
    fields.append(riv_from_zero(UlBwp, UlBwp), 4);
    fields.append(tdra, 4);
    fields.append(0, 1); // Frequency hopping.
    fields.append(MCS, 5);
    fields.append(grant.ndi, 1);
    fields.append(grant.rv, 2);
    fields.append(grant.harq, 4);
    fields.append(1, 2); // TPC.
    // Remaining bits pad 0_0 to the same payload size as 1_0.
    return {fields.bytes, crc_rnti, UlCce};
}

std::optional<Grant> parse(const WireBits &payload)
{
    Payload fields{payload};
    const bool dl = fields.take(1);
    const auto freq = fields.take(dl ? 13 : 4);
    const auto tdra = fields.take(4);
    const auto mapping = fields.take(1);
    const auto mcs = fields.take(5);
    const auto ndi = fields.take(1);
    const auto rv = fields.take(2);
    const auto harq = fields.take(4);
    if (mapping)
        return std::nullopt;
    if (dl) {
        if (freq != riv_from_zero(DlBwp, DlAllocation) || tdra || mcs != 14)
            return std::nullopt;
        fields.take(4); // DAI and PUCCH TPC.
        if (fields.take(3) != 0)
            return std::nullopt;
        return Grant{true, 0, DlAllocation, DlStart, 13, mcs, harq, rv, ndi, 0, fields.take(3) + 1};
    }
    if (freq != riv_from_zero(UlBwp, UlBwp) || tdra >= K2.size() || mcs != MCS)
        return std::nullopt;
    return Grant{false, 0, RB, 2, 12, mcs, harq, rv, ndi, K2[tdra], 0};
}

std::vector<uint8_t> encode_dl_polar(std::span<const uint8_t> bits, std::span<const uint32_t> place,
                                     std::span<const uint32_t> mapping, std::optional<uint16_t> dci_rnti)
{
    std::array<uint8_t, Mother> mother{};
    std::vector<uint8_t> coded(mapping.size());
    Arg a{};
    a.v[0] = 1; a.v[1] = place.size(); a.v[2] = bits.size(); a.v[3] = mapping.size();
    a.v[5] = dci_rnti.has_value(); a.v[6] = dci_rnti.value_or(0);
    a.p[0] = address(bits.data()); a.p[1] = address(place.data()); a.p[2] = address(mother.data());
    pdcch_stage_14(a, 1);
    a.p[0] = address(mother.data()); a.p[1] = address(mapping.data()); a.p[2] = address(coded.data());
    pdcch_stage_8(a, mapping.size());
    return coded;
}

std::optional<std::vector<uint8_t>> decode_dl_polar(std::span<const float> input, std::span<const uint32_t> place,
    std::span<const uint32_t> mapping, unsigned payload, std::optional<uint16_t> dci_rnti)
{
    std::array<float, Mother> llr{};
    for (unsigned i = 0; i < mapping.size(); ++i)
        llr[mapping[i]] += input[i];
    std::array<uint8_t, Mother> partial;
    std::vector<uint8_t> info(payload + 24);
    decode_node(std::span(llr).first(place.size()), std::span(partial).first(place.size()), 0, place, info);
    unsigned expected = 0;
    for (auto bit : std::span(info).subspan(payload))
        expected = (expected << 1) | bit;
    info.resize(payload);
    if ((crc24c(info, dci_rnti.has_value()) ^ dci_rnti.value_or(0)) != expected)
        return std::nullopt;
    return info;
}

void transmit(SlotId at, const Pdu &pdu, uint16_t scrambling_rnti, std::span<uint32_t> grid)
{
    std::array<uint8_t, PayloadBits> bits;
    for (unsigned i = 0; i < bits.size(); ++i)
        bits[i] = Payload::bit_at(pdu.payload, i);
    const auto coded = encode_dl_polar(bits, dci_tables::place, dci_tables::mapping, pdu.crc_rnti);

    std::array<uint32_t, 2 * GoldWords> gold{};
    Gold data(data_seed(scrambling_rnti)), pilot(pilot_seed(at));
    for (unsigned i = 0; i < 32 * GoldWords; ++i) {
        gold[i / 32] |= data.next() << (i % 32);
        gold[GoldWords + i / 32] |= pilot.next() << (i % 32);
    }
    const auto &positions = pdu.cce == DlCce ? dci_tables::candidate0 : dci_tables::candidate4;
    std::array<IQ, DlTones> mapped{};
    Arg a{};
    a.v[0] = ReCount; a.v[1] = GoldWords;
    a.f[0] = a.f[1] = 1.f;
    a.p[0] = address(positions.data()); a.p[1] = address(gold.data());
    a.p[2] = address(coded.data()); a.p[3] = address(mapped.data());
    pdcch_stage_16(a, ReCount);
    for (unsigned i = 0; i < positions.size(); i += 4) {
        const auto re = positions[i];
        grid[2 * re] = std::bit_cast<uint32_t>(mapped[re].r);
        grid[2 * re + 1] = std::bit_cast<uint32_t>(mapped[re].i);
    }
}

Reception receive(SlotId at, unsigned cce, uint16_t rnti, std::span<const IQ> grid, Search search)
{
    const auto rbs = cce * 6;
    const auto first = rbs * 12;
    Gold pilot(pilot_seed(at));
    for (unsigned i = 0; i < rbs * 6; ++i)
        pilot.next();
    constexpr float qpsk = .7071067811865475f;
    IQ h{};
    for (unsigned k = 1; k < ReCount; k += 4) {
        const auto re = pilot.next() ? -qpsk : qpsk;
        const auto im = pilot.next() ? -qpsk : qpsk;
        const auto y = grid[first + k];
        h.r += y.r * re + y.i * im;
        h.i += y.i * re - y.r * im;
    }
    if (h.r * h.r + h.i * h.i < 1e-8f)
        return {Status::absent, std::nullopt};

    std::array<float, Coded> llr{};
    Gold data(data_seed(search == Search::ue ? rnti : 0));
    unsigned bit = 0;
    for (unsigned k = 0; k < ReCount; ++k) {
        if (k % 4 == 1)
            continue;
        const auto y = grid[first + k];
        const auto re = y.r * h.r + y.i * h.i;
        const auto im = y.i * h.r - y.r * h.i;
        llr[bit++] = data.next() ? -re : re;
        llr[bit++] = data.next() ? -im : im;
    }
    const auto info = decode_dl_polar(llr, dci_tables::place, dci_tables::mapping, PayloadBits, rnti);
    if (!info)
        return {Status::crc_failed, std::nullopt};
    Payload payload;
    for (unsigned value : *info)
        payload.append(value, 1);
    if (search != Search::ue) {
        Payload fields(payload.bytes);
        const bool valid = fields.take(13) == riv_from_zero(DlBwp, DlAllocation) && !fields.take(4)
            && !fields.take(1) && fields.take(5) == 14 && !fields.take(2)
            && (search != Search::system_information || !fields.take(1));
        if (!valid)
            return {Status::unsupported, std::nullopt};
        return {Status::decoded, Grant{true, 0, DlAllocation, DlStart, 13, 14, 0, 0, 0, 0, 0}};
    }
    auto grant = parse(payload.bytes);
    if (!grant || grant->downlink != (cce == DlCce))
        return {Status::unsupported, std::nullopt};
    return {Status::decoded, grant};
}
} // namespace aerial::offline::dci
