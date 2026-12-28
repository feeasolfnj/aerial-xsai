/* SPDX-License-Identifier: Apache-2.0 */
#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <span>

namespace aerial::pdsch {
constexpr unsigned PayloadBytes = 1857;
constexpr unsigned Carrier = 1272;
constexpr unsigned GridSamples = 14 * Carrier;

struct Config {
    unsigned slot, start_symbol, dmrs_mask, dmrs_id, scid, rnti, data_id;
    float beta_data, beta_dmrs;
    bool packed_fp16;
    unsigned rv = 0;
};

struct Tables {
    std::array<uint32_t, 47 + 2 * 316> graph;
    std::array<uint32_t, 2 * ((27600 + 31) / 32)> gold;
};

Tables load_tables(const std::filesystem::path &directory);

// Interleaved complex grid, represented by words. Pre-populated REs outside
// the allocation remain available for PDCCH, SSB and CSI-RS.
void transmit(const Tables &tables, const Config &config,
              std::span<const uint8_t> payload, std::span<uint32_t> grid);
}
