/* SPDX-License-Identifier: Apache-2.0 */
#include "long_uci.hpp"
#include "pucch_tables.hpp"
#include "../cuphy-cpu/uci_decoder.hpp"

#include <bit>
#include <cmath>
#include <fstream>
#include <numbers>
#include <string>
#include <utility>

namespace {
constexpr float Scs = 30000.f;
constexpr unsigned tones = 12;

template<class T>
std::vector<T> table(const std::filesystem::path &file, unsigned count, bool allow_tail = false)
{
    std::ifstream input(file, std::ios::binary);
    std::vector<T> out(count);
    if (!input.read(reinterpret_cast<char *>(out.data()), count * sizeof(T)) || (!allow_tail && input.peek() != EOF))
        throw std::runtime_error("Invalid PUCCH table " + file.string());
    return out;
}

struct Allocation {
    unsigned coded, modulation, dmrs_mask;
};

Allocation allocation(const cuphyPucchUciPrm_t &u, PucchF4Occ occ)
{
    if (u.formatType == 2)
        return {unsigned(u.nSym) * u.prbSize * 16, 2, 0};
    const auto *patterns = u.AddDmrsFlag ? pucch_tables::f3_extra : pucch_tables::f3_default;
    const unsigned mask = patterns[u.nSym - 4];
    const unsigned qm = u.pi2Bpsk ? 1 : 2;
    return {(u.nSym - std::popcount(mask)) * u.prbSize * tones * qm / (u.formatType == 4 ? occ.length : 1), qm, mask};
}

unsigned largest_prime_below(unsigned f)
{
    for (unsigned k = f - 1; k > 1; --k) {
        unsigned divisor = 2;
        while (divisor * divisor <= k && k % divisor)
            ++divisor;
        if (divisor * divisor > k)
            return k;
    }
    throw std::runtime_error("PUCCH F3 prime is undefined");
}

void frontend_f2(const PucchLongTables &t, unsigned slot, const cuphyPucchUciPrm_t &u,
                 std::span<const IQ> iq, std::vector<float> &llr, PucchLongResult &out)
{
    const unsigned ns = u.nSym, nr = u.nUplinkStreams, rb = u.prbSize, pilots = 4 * rb;
    const unsigned first = unsigned(u.bwpStart) + u.startPrb;
    const unsigned second = u.freqHopFlag ? unsigned(u.bwpStart) + u.secondHopPrb : first;
    const unsigned words = (std::max(unsigned(llr.size()), 8 * (std::max(first, second) + rb)) + 31) / 32;
    std::array<uint32_t, 3> offset{}, seed{(uint32_t(u.rnti) << 15) + u.dataScramblingId};
    for (unsigned s = 0; s < ns; ++s) {
        const unsigned id = u.DmrsScramblingId;
        seed[s + 1] = ((1ull << 17) * (14 * slot + u.startSym + s + 1) * (2 * id + 1) + 2 * id) & 0x7fffffffu;
    }
    std::vector<uint32_t> gold((ns + 1) * words);
    std::vector<IQ> pilot(ns * pilots), ls(ns * nr * pilots), estimate(iq.size());
    std::array<float, 5> metrics;
    pucch_stage(15, (ns + 1) * words, {seed.data(), offset.data(), t.gold.data(), gold.data()}, {ns + 1, words});
    pucch_stage(18, ns * nr * pilots, {iq.data(), gold.data(), pilot.data(), ls.data()}, {ns, nr, rb, words, first, second});
    pucch_stage(19, iq.size(), {ls.data(), t.f2_filters[std::min(rb, 4u) - 1].data(), estimate.data()}, {ns, nr, rb});
    pucch_stage(20, 1, {iq.data(), pilot.data(), estimate.data(), ls.data(), metrics.data()}, {ns, nr, rb}, {Scs});
    pucch_stage(21, llr.size() / 2, {iq.data(), estimate.data(), metrics.data(), gold.data(), llr.data()}, {ns, nr, rb, words});
    const float threshold_db = u.DTXthreshold <= CUPHY_DEFAULT_EXT_DTX_THRESHOLD ? -10.f : u.DTXthreshold;
    out.signal = metrics[2];
    out.noise = metrics[1];
    out.rssi = metrics[3];
    out.ta = metrics[4];
    out.dtx = out.signal <= 0 || 10.f * std::log10(out.signal / out.noise) < threshold_db;
}

void frontend_f3(const PucchLongTables &t, unsigned slot, unsigned hop_id, const cuphyPucchUciPrm_t &u,
                 Allocation a, std::span<const IQ> iq, std::vector<float> &llr, PucchLongResult &out, PucchF4Occ occ)
{
    const unsigned ns = u.nSym, nr = u.nUplinkStreams, rb = u.prbSize, f = rb * tones;
    const unsigned group = hop_id % 30, prime = f >= 36 ? largest_prime_below(f) : 0;
    const unsigned root = (prime * (group + 1) + 15) / 31, words = (a.coded + 31) / 32;
    auto shift = pucch_gold_bytes(hop_id, 8 * (14 * slot + u.startSym), ns);
    const bool f4 = u.formatType == 4;
    constexpr unsigned f4_shift[]{0, 6, 3, 9};
    const unsigned m0 = f4 ? f4_shift[occ.index] : 0;
    std::vector<unsigned> dmrs, data;
    for (unsigned i = 0; i < ns; ++i) {
        shift[i] = (shift[i] + m0) % tones;
        ((a.dmrs_mask >> i) & 1u ? dmrs : data).push_back(i);
    }
    const unsigned nd = dmrs.size(), na = data.size();
    const auto &phi = f == 12 ? t.phi12 : t.phi24;
    std::vector<IQ> pilot(nd * f), ls(nd * nr * f), estimate(ls.size()), eq(na * f), idft(na * f), twiddles(f);
    for (unsigned k = 0; k < f; ++k) {
        const double phase = 2 * std::numbers::pi * k / f;
        twiddles[k] = {float(std::cos(phase)), float(std::sin(phase))};
    }
    const uint32_t seed = (uint32_t(u.rnti) << 15) + u.dataScramblingId, offset = 0;
    std::vector<uint32_t> gold(words);
    std::array<float, 4> metrics;
    pucch_stage(26, nd * f, {iq.data(), dmrs.data(), shift.data(), phi.data(), t.phase.data(), pilot.data(), ls.data()},
                {ns, nr, f, nd, na, group, prime, root, a.modulation});
    pucch_stage(27, ls.size(), {ls.data(), t.f3_filters[std::min(rb, 4u) - 1].data(), estimate.data()}, {ns, nr, f, nd});
    pucch_stage(28, 1, {iq.data(), dmrs.data(), pilot.data(), estimate.data(), metrics.data()}, {ns, nr, f, nd}, {Scs});
    pucch_stage(29, na * f, {iq.data(), data.data(), estimate.data(), metrics.data(), eq.data()}, {ns, nr, f, nd, na});
    pucch_stage(30, na * f, {eq.data(), twiddles.data(), idft.data()}, {ns, nr, f, nd, na});
    const unsigned data_width = f4 ? f / occ.length : f;
    std::vector<IQ> despread;
    const IQ *symbols = idft.data();
    if (f4) {
        // TS 38.211 block-wise OCC is applied before the TX DFT. Undo it after the RX IDFT.
        constexpr IQ conjugate_phases[]{ {1, 0}, {0, 1}, {-1, 0}, {0, -1} };
        despread.resize(na * data_width);
        for (unsigned s = 0; s < na; ++s)
            for (unsigned k = 0; k < data_width; ++k) {
                IQ value{};
                for (unsigned j = 0; j < occ.length; ++j) {
                    const auto x = idft[s * f + j * data_width + k];
                    const auto w = conjugate_phases[(j * occ.index * (4 / occ.length)) % 4];
                    value.r += x.r * w.r - x.i * w.i;
                    value.i += x.r * w.i + x.i * w.r;
                }
                despread[s * data_width + k] = {value.r / occ.length, value.i / occ.length};
            }
        symbols = despread.data();
    }
    pucch_stage(15, words, {&seed, &offset, t.gold.data(), gold.data()}, {1, words});
    pucch_stage(31, llr.size(), {symbols, gold.data(), metrics.data(), llr.data()},
                {ns, nr, data_width, nd, na, group, prime, root, a.modulation});
    out.noise = metrics[0];
    out.signal = metrics[1];
    out.rssi = metrics[2];
    out.ta = metrics[3];
    // Preserve the validated F3 energy gate. Custom thresholds need separate calibration.
    out.dtx = out.signal < 1e-8f;
}
} // namespace

PucchLongTables::PucchLongTables(const std::filesystem::path &path)
    : phase(table<IQ>(path / "pucch0_phase.bin", 144)), phi12(table<int8_t>(path / "f3_phi12.bin", 360)),
      phi24(table<int8_t>(path / "f3_phi24.bin", 720)), gold(table<uint32_t>(path / "gold_lut.bin", 432, true)),
      rm(table<uint32_t>(path / "rm_codebook.bin", 2048))
{
    for (unsigned k = 1; k <= 4; ++k) {
        f2_filters[k - 1] = table<IQ>(path / ("f2_W" + std::to_string(k) + ".bin"), 48 * k * k);
        f3_filters[k - 1] = table<IQ>(path / ("f3_W" + std::to_string(k) + ".bin"), 144 * k * k);
    }
}

bool pucch_long_supported(const cuphyPucchUciPrm_t &u, PucchF4Occ occ)
{
    const unsigned payload = unsigned(u.bitLenHarq) + u.bitLenSr + u.bitLenCsiPart1;
    if (!payload || payload > 1706 || u.bitLenSr > 4 || !u.prbSize || u.prbSize > 16
        || u.groupHopFlag || u.timeDomainOccIdx || u.initialCyclicShift || u.AddDmrsFlag > 1 || u.pi2Bpsk > 1
        || u.dataScramblingId > 1023 || u.nBitsCsi2 || u.uciP1P2Crpd_t.numPart2s)
        return false;
    if (u.formatType == 2) {
        if (u.nSym < 1 || u.nSym > 2 || u.pi2Bpsk || u.AddDmrsFlag || (u.freqHopFlag && u.nSym != 2))
            return false;
    } else if (u.nSym < 4 || u.nSym > 14 || (u.prbSize > 4 && u.prbSize % 4) || u.freqHopFlag
               || (u.AddDmrsFlag && u.nSym < 10) || u.DTXthreshold > CUPHY_DEFAULT_EXT_DTX_THRESHOLD) {
        return false;
    }
    if (u.formatType == 4 && (u.prbSize != 1 || !occ.valid()))
        return false;
    return uci_code_supported(payload, allocation(u, occ).coded);
}

PucchLongResult pucch_decode_long(const PucchLongTables &t, unsigned slot, unsigned hop_id,
                                  const cuphyPucchUciPrm_t &u, std::span<const IQ> iq, unsigned list, PucchF4Occ occ)
{
    const Allocation a = allocation(u, occ);
    const unsigned payload = unsigned(u.bitLenHarq) + u.bitLenSr + u.bitLenCsiPart1;
    PucchLongResult out{};
    std::vector<float> llr(a.coded);
    if (u.formatType == 2)
        frontend_f2(t, slot, u, iq, llr, out);
    else
        frontend_f3(t, slot, hop_id, u, a, iq, llr, out, occ);
    if (out.dtx) {
        out.bits.assign(payload, 0);
        out.ta = 0;
        return out;
    }
    auto decoded = decode_uci(llr, payload, list, a.modulation, t.rm);
    out.bits = std::move(decoded.bits);
    out.crc_ok = decoded.crc_ok;
    return out;
}
