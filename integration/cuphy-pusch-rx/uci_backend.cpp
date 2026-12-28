/* SPDX-License-Identifier: Apache-2.0 */
#include "uci_backend.hpp"
#include "pusch_rx.hpp"
#include "pusch_rm.hpp"

#include <algorithm>
#include <stdexcept>

namespace {
using enum PuschUci::Segment;
constexpr unsigned AckBeta8[]{8,16,20,25,32,40,50,64,80,101,127,160,248,400,640,1008};
constexpr unsigned CsiBeta8[]{9,10,11,13,14,16,18,20,23,25,28,32,40,50,64,80,101,127,160};
constexpr unsigned Alpha100[]{50,65,80,100};
constexpr unsigned NotDtxChecked = 5;

unsigned ceil_div(uint64_t a, unsigned b)
{
    return (a + b - 1) / b;
}

unsigned requested_re(const PuschUci &cfg, unsigned bits, unsigned beta8)
{
    const unsigned crc = bits <= 11 ? 0 : bits <= 19 ? 6 : 11;
    if (cfg.has_data)
        return ceil_div((bits + crc) * beta8 * RE, 8 * CB * K);
    return ceil_div(uint64_t(bits + crc) * beta8 * 10240u, 8 * QM * cfg.code_rate);
}

struct Allocation {
    unsigned ack_re, reserved_re, csi1_re, csi2_re, sch_re;
};

Allocation allocate(const PuschUci &cfg, unsigned csi2_bits)
{
    const unsigned cap = ceil_div(Alpha100[cfg.alpha] * RE, 100);
    const unsigned ack_beta = AckBeta8[cfg.beta[ack]];
    const unsigned ack_re = std::min(requested_re(cfg, cfg.lengths[ack], ack_beta), cap);
    const bool short_ack = cfg.lengths[ack] <= 2;
    const unsigned reserved = short_ack ? std::min(requested_re(cfg, 2, ack_beta), cap) : 0;
    const unsigned removed_ack = short_ack ? 0 : ack_re;
    const unsigned csi1_free = (cfg.has_data ? cap : RE) - (short_ack ? reserved : ack_re);
    const unsigned csi1_req = requested_re(cfg, cfg.lengths[csi1], CsiBeta8[cfg.beta[csi1]]);
    const unsigned csi1_re = cfg.lengths[csi1] == 0 ? 0
        : !cfg.has_data && cfg.csi2_reports.empty() ? csi1_free : std::min(csi1_req, csi1_free);
    const unsigned csi2_free = (cfg.has_data ? cap : RE) - removed_ack - csi1_re;
    const unsigned csi2_re = csi2_bits == 0 ? 0 : !cfg.has_data ? csi2_free
        : std::min(requested_re(cfg, csi2_bits, CsiBeta8[cfg.beta[csi2]]), csi2_free);
    return {ack_re, reserved, csi1_re, csi2_re,
            cfg.has_data ? RE - removed_ack - csi1_re - csi2_re : 0};
}

using Mask = std::array<bool, RE>;
Mask select_re(unsigned count, const Mask &available)
{
    Mask selected{};
    for (unsigned base = 0; base < RE && count; base += F) {
        std::array<unsigned, F> candidates;
        unsigned n = 0;
        for (unsigned i = base; i < base + F; ++i)
            if (available[i])
                candidates[n++] = i;
        const unsigned take = std::min(count, n);
        if (!take)
            continue;
        const unsigned step = n / take;
        for (unsigned i = 0; i < take; ++i)
            selected[candidates[i * step]] = true;
        count -= take;
    }
    if (count)
        throw std::logic_error("PUSCH UCI allocation exceeds available RE");
    return selected;
}

Mask exclude(Mask available, const Mask &mask)
{
    for (unsigned i = 0; i < RE; ++i)
        available[i] = available[i] && !mask[i];
    return available;
}

std::array<bool, G> scrambling_bits(PuschScrambling config)
{
    uint32_t x1 = 1, x2 = (config.rnti << 15) + config.data_id;
    std::array<bool, G> bits;
    for (unsigned i = 0; i < 1600 + G; ++i) {
        if (i >= 1600)
            bits[i - 1600] = (x1 ^ x2) & 1u;
        x1 = (x1 >> 1) | (((x1 ^ (x1 >> 3)) & 1u) << 30);
        x2 = (x2 >> 1) | (((x2 ^ (x2 >> 1) ^ (x2 >> 2) ^ (x2 >> 3)) & 1u) << 30);
    }
    return bits;
}

unsigned gather(const Buffers &b, const std::array<bool, G> &gold, const Mask &mask,
                const Mask &erased, bool simplex_repeat, std::span<float> result)
{
    unsigned n = 0;
    for (unsigned i = 0; i < RE; ++i) {
        if (!mask[i])
            continue;
        for (unsigned j = 0; j < QM; ++j) {
            const unsigned k = i * QM + j;
            // QPSK simplex y repeats the previous *scrambled* bit.
            const unsigned scramble = simplex_repeat ? i * QM : k;
            result[n++] = erased[i] ? 0.f : gold[scramble] ? -b.raw[k] : b.raw[k];
        }
    }
    return n;
}

bool supports_segment(unsigned payload, unsigned re)
{
    return !payload || uci_code_supported(payload, re * QM);
}
} // namespace

bool configure_pusch_uci(PuschUci &cfg, const cuphyUciOnPuschPrm_t &spec,
                         const std::vector<std::vector<uint16_t>> &maps, bool has_data, unsigned code_rate)
{
    if ((!spec.nBitsHarq && !spec.nBitsCsi1) || spec.nBitsHarq > G || spec.nBitsCsi1 > G
        || spec.alphaScaling >= std::size(Alpha100) || spec.betaOffsetHarqAck >= std::size(AckBeta8)
        || spec.betaOffsetCsi1 >= std::size(CsiBeta8) || spec.betaOffsetCsi2 >= std::size(CsiBeta8)
        || spec.nCsi2Reports > CUPHY_MAX_N_CSI2_REPORTS_PER_UE || spec.nCsiReports || spec.nRanksBits
        || (spec.nCsi2Reports && (!spec.pCalcCsi2SizePrms || spec.nBitsCsi1 < 12))
        || (!has_data && (!code_rate || code_rate > 10240))
        // The no-data HARQ=1 + CSI1-only case uses a distinct two-bit HARQ mapping.
        || (!has_data && spec.nBitsHarq == 1 && spec.nBitsCsi1 && !spec.nCsi2Reports))
        return false;
    cfg.lengths = {spec.nBitsHarq, spec.nBitsCsi1, 0};
    cfg.beta = {spec.betaOffsetHarqAck, spec.betaOffsetCsi1, spec.betaOffsetCsi2};
    cfg.alpha = spec.alphaScaling;
    cfg.has_data = has_data;
    cfg.code_rate = code_rate;
    unsigned min_length = 0, max_length = 0;
    cfg.csi2_reports.reserve(spec.nCsi2Reports);
    for (unsigned n = 0; n < spec.nCsi2Reports; ++n) {
        const auto &r = spec.pCalcCsi2SizePrms[n];
        if (!r.nPart1Prms || r.nPart1Prms > std::size(r.prmSizes) || r.csi2sizeMapIdx >= maps.size())
            return false;
        unsigned index_bits = 0;
        for (unsigned i = 0; i < r.nPart1Prms; ++i) {
            if (!r.prmSizes[i] || r.prmOffsets[i] + r.prmSizes[i] > cfg.lengths[csi1])
                return false;
            index_bits += r.prmSizes[i];
        }
        const auto &map = maps[r.csi2sizeMapIdx];
        if (index_bits > 15 || map.size() != (1u << index_bits))
            return false;
        const auto [small, large] = std::minmax_element(map.begin(), map.end());
        min_length += *small;
        max_length += *large;
        if (max_length > G)
            return false;
        cfg.csi2_reports.push_back({r, map});
    }
    const auto basic = allocate(cfg, 0);
    if (!supports_segment(cfg.lengths[ack], basic.ack_re) || !supports_segment(cfg.lengths[csi1], basic.csi1_re))
        return false;
    // Validate the range before the slot runs, including every length the maps could return.
    for (unsigned length = min_length; length <= max_length; ++length) {
        const auto a = allocate(cfg, length);
        if ((cfg.has_data && !a.sch_re) || !supports_segment(length, a.csi2_re))
            return false;
    }
    return true;
}

PuschUciResult receive_pusch_uci(Buffers &b, const PuschUci &cfg, unsigned list)
{
    PuschUciResult out;
    const auto gold = scrambling_bits(b.scrambling);
    const auto basic = allocate(cfg, 0);
    Mask available;
    available.fill(true);
    const auto reserved = select_re(basic.reserved_re, available);
    const bool short_ack = cfg.lengths[ack] <= 2;
    const auto ack_mask = select_re(basic.ack_re, short_ack ? reserved : available);
    if (!short_ack)
        available = exclude(available, ack_mask);
    const Mask erasures = short_ack ? ack_mask : Mask{};
    const auto csi1_mask = select_re(basic.csi1_re, exclude(available, reserved));
    available = exclude(available, csi1_mask);
    const auto decode = [&](unsigned payload, const Mask &positions, const Mask &erased) {
        std::array<float, G> llr;
        const auto n = gather(b, gold, positions, erased, payload == 1, llr);
        return decode_uci(std::span(llr).first(n), payload, list, QM, PuschRmCodebook);
    };
    if (cfg.lengths[ack])
        out.segments[ack] = decode(cfg.lengths[ack], ack_mask, {});
    if (cfg.lengths[csi1])
        out.segments[csi1] = decode(cfg.lengths[csi1], csi1_mask, {});
    if (!cfg.csi2_reports.empty() && !out.segments[csi1].crc_ok)
        return out;  // An invalid CSI1 cannot safely determine the UL-SCH allocation.
    unsigned csi2_bits = 0;
    for (const auto &report : cfg.csi2_reports) {
        const auto &r = report.fields;
        unsigned index = 0;
        for (unsigned i = 0; i < r.nPart1Prms; ++i)
            for (unsigned j = 0; j < r.prmSizes[i]; ++j)
                index = (index << 1) | out.segments[csi1].bits[r.prmOffsets[i] + j];
        csi2_bits += report.sizes[index];
    }
    if (csi2_bits) {
        const auto csi2_mask = select_re(allocate(cfg, csi2_bits).csi2_re, available);
        out.segments[csi2] = decode(csi2_bits, csi2_mask, erasures);
        available = exclude(available, csi2_mask);
    }
    if (cfg.has_data)
        out.sch_bits = gather(b, gold, available, erasures, false, b.llr);
    return out;
}

void copy_pusch_uci(const PuschUci &cfg, const PuschUciResult &result, cuphyPuschDataOut_t &out)
{
    auto &offset = *out.pUciOnPuschOutOffsets;
    offset = {};
    unsigned bytes = 0, flags = 0;
    out.totNumUciSegs = 0;
    if (out.pNumCsi2Bits)
        *out.pNumCsi2Bits = result.segments[csi2].bits.size();
    const auto copy = [&](PuschUci::Segment type, uint32_t &byte_offset, uint16_t &crc_offset, uint8_t *status) {
        const auto &part = result.segments[type];
        if (part.bits.empty()) {
            if (status && type == csi2 && !cfg.csi2_reports.empty())
                *status = result.segments[csi1].crc_ok ? NotDtxChecked : CUPHY_FAPI_CRC_FAILURE;
            return;
        }
        byte_offset = bytes;
        const unsigned padded = 4 * ceil_div(part.bits.size(), 32);
        std::fill_n(out.pUciPayloads + bytes, padded, 0);
        for (unsigned i = 0; i < part.bits.size(); ++i)
            out.pUciPayloads[bytes + i / 8] |= part.bits[i] << (i % 8);
        bytes += padded;
        if (part.bits.size() > 11) {
            crc_offset = flags++;
            out.pUciCrcFlags[crc_offset] = !part.crc_ok;
            *status = part.crc_ok ? CUPHY_FAPI_CRC_PASS : CUPHY_FAPI_CRC_FAILURE;
        } else {
            *status = NotDtxChecked;
        }
        ++out.totNumUciSegs;
    };
    copy(ack, offset.harqPayloadByteOffset, offset.harqCrcFlagOffset, out.HarqDetectionStatus);
    copy(csi1, offset.csi1PayloadByteOffset, offset.csi1CrcFlagOffset, out.CsiP1DetectionStatus);
    copy(csi2, offset.csi2PayloadByteOffset, offset.csi2CrcFlagOffset, out.CsiP2DetectionStatus);
}
