/* SPDX-License-Identifier: Apache-2.0 */
#include "link.hpp"
#include "gold.hpp"
#include "../../kernels/pusch/args.h"
#include "../../notebook/vx_spawn2.h"

#include <cmath>
#include <stdexcept>

namespace aerial_link_ue_stage_context {
CpuIndex blockIdx;
alignas(16) uint32_t cpu_local_words[2];
}

void dl_decode_10(arg_t &, unsigned);
void dl_decode_11(arg_t &, unsigned);
void dl_decode_12(arg_t &, unsigned);

namespace aerial::offline {
namespace {
constexpr unsigned DlCodeBits = 27600;
constexpr unsigned DlN = 68, DlZ = 352, DlEdges = 316, DlBlocks = 2;
static_assert(DlCodeBits == (13 * DlTones - 3 * (DlTones / 2)) * 4);

IQ estimate_channel(const std::vector<IQ> &grid, const pdsch::Config &cfg)
{
    IQ correlation{};
    float energy = 0;
    for (unsigned s = 0; s < 14; ++s) {
        if (!(cfg.dmrs_mask & (1u << s)))
            continue;
        const uint32_t seed =
            ((1ull << 17) * (14 * cfg.slot + s + 1) * (2 * cfg.dmrs_id + 1) + 2 * cfg.dmrs_id + cfg.scid)
            & 0x7fffffffu;
        Gold pilot(seed);
        constexpr float scale = .707106781186547f;
        for (unsigned k = 0; k < DlTones; k += 2) {
            const float real = (pilot.next() ? -scale : scale) * cfg.beta_dmrs;
            const float imag = (pilot.next() ? -scale : scale) * cfg.beta_dmrs;
            const auto x = grid[s * DlTones + k];
            correlation.r += x.r * real + x.i * imag;
            correlation.i += x.i * real - x.r * imag;
            energy += real * real + imag * imag;
        }
    }
    if (energy == 0)
        throw std::invalid_argument("Missing simulated downlink DMRS");
    return {correlation.r / energy, correlation.i / energy};
}

constexpr auto crc24a_table()
{
    std::array<uint32_t, 256> table{};
    for (unsigned i = 0; i < table.size(); ++i) {
        uint32_t reg = i << 16;
        for (unsigned j = 0; j < 8; ++j)
            reg = ((reg << 1) & 0xffffffu) ^ ((reg >> 23) ? 0x864cfbu : 0u);
        table[i] = reg;
    }
    return table;
}

uint64_t address(const void *p) { return reinterpret_cast<uintptr_t>(p); }

} // namespace

SimulatedUe::SimulatedUe(const std::string &rx_assets, const std::filesystem::path &tx_tables)
    : dl_tables_(pdsch::load_tables(tx_tables))
{
    if (!load_rx_assets(ul_, rx_assets))
        throw std::runtime_error("Cannot load simulated UE uplink assets");
}

Decoded<DlPayload> SimulatedUe::downlink(const pdsch::Config &cfg, const std::vector<IQ> &grid) const
{
    if (grid.size() != 14 * DlTones)
        throw std::invalid_argument("Invalid simulated UE grid");
    const IQ h = estimate_channel(grid, cfg);
    const float power = h.r * h.r + h.i * h.i;
    Decoded<DlPayload> result;
    if (!(power > 1e-8f))
        return result;

    std::vector<float> llrs;
    llrs.reserve(DlCodeBits);
    Gold scramble((cfg.rnti << 15) + cfg.data_id);
    for (unsigned s = cfg.start_symbol; s < cfg.start_symbol + 13; ++s)
        for (unsigned k = 0; k < DlTones; ++k) {
            if ((cfg.dmrs_mask & (1u << s)) && k % 2 == 0)
                continue;
            const auto y = grid[s * DlTones + k];
            const float re = (h.r * y.r + h.i * y.i) / (power * cfg.beta_data);
            const float im = (h.r * y.i - h.i * y.r) / (power * cfg.beta_data);
            constexpr float threshold = .632455532f;
            for (const float metric : {re, im, threshold - std::abs(re), threshold - std::abs(im)})
                llrs.push_back((scramble.next() ? -20.f : 20.f) * metric);
        }
    if (llrs.size() != DlCodeBits)
        throw std::runtime_error("Wrong downlink soft-bit count");

    constexpr unsigned positions = DlBlocks * DlN * DlZ;
    std::vector<float> app(positions), soft(positions), messages(DlBlocks * DlEdges * DlZ);
    std::vector<uint8_t> hard(positions);
    std::array<uint32_t, 2 * DlBlocks> stats{};
    constexpr auto table = crc24a_table();
    arg_t args{};
    args.ndi = 1;
    args.rv = cfg.rv;
    args.max_iter = 12;
    args.p[0] = address(llrs.data());
    args.p[1] = address(app.data());
    args.p[2] = address(soft.data());
    dl_decode_10(args, positions);
    args.p[0] = address(app.data());
    args.p[1] = address(messages.data());
    args.p[2] = address(dl_tables_.graph.data());
    args.p[3] = address(hard.data());
    args.p[4] = address(stats.data());
    dl_decode_11(args, DlBlocks);
    args.p[0] = address(hard.data());
    args.p[1] = address(result.payload.data());
    args.p[2] = address(&result.crc);
    args.p[3] = address(table.data());
    dl_decode_12(args, 1);
    if (stats[1] || stats[3])
        result.crc |= 1;
    return result;
}

std::vector<IQ> SimulatedUe::uplink(SlotId at, unsigned rv, const UlPayload &payload, uint16_t rnti)
{
    return uplink(at, rv, payload, PuschScrambling{rnti});
}

std::vector<IQ> SimulatedUe::uplink(SlotId at, unsigned rv, const UlPayload &payload, PuschScrambling scrambling)
{
    ul_.payload = payload;
    ul_.scrambling = scrambling;
    transmit(ul_, rv, at.slot);
    std::vector<IQ> active;
    active.reserve(NS * F);
    for (unsigned s = 0; s < NS; ++s) {
        const auto first = ul_.grid.begin() + s * CARRIER;
        active.insert(active.end(), first, first + F);
    }
    return ofdm_tx(active, UlFft, F, cyclic_prefix(UlFft));
}
} // namespace aerial::offline
