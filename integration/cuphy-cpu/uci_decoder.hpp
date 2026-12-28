/* SPDX-License-Identifier: Apache-2.0 */
#pragma once

#include <cstdint>
#include <span>
#include <vector>

struct UciDecodeResult {
    std::vector<uint8_t> bits;
    bool crc_ok = false;
};

bool uci_code_supported(unsigned payload, unsigned coded);
UciDecodeResult decode_uci(std::span<const float> llr, unsigned payload, unsigned list,
                           unsigned modulation, std::span<const uint32_t> rm);
