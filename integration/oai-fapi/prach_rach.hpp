/* SPDX-License-Identifier: Apache-2.0 */
#pragma once

#include <cstdint>
#include <span>
#include <vector>

struct PrachRachOccasion {
    uint16_t physical_cell_id;
    uint8_t symbol, frequency;
    float rssi_db, gain_db;
    std::span<const uint32_t> preambles;
    std::span<const float> delay_seconds, power_linear;
};

std::vector<uint8_t> pack_oai_rach_indication(uint16_t frame, uint16_t slot, uint8_t highest_mu, float ta_offset_us,
                                           std::span<const PrachRachOccasion> occasions);
