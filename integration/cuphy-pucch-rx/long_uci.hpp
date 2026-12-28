/* SPDX-License-Identifier: Apache-2.0 */
#pragma once

#include "stage.hpp"
#include "pucch_f4.hpp"
#include <cuphy_api.h>

#include <array>
#include <filesystem>
#include <span>
#include <vector>

struct PucchLongTables {
    std::array<std::vector<IQ>, 4> f2_filters, f3_filters;
    std::vector<IQ> phase;
    std::vector<int8_t> phi12, phi24;
    std::vector<uint32_t> gold, rm;

    explicit PucchLongTables(const std::filesystem::path &directory);
};

struct PucchLongResult {
    std::vector<uint8_t> bits;
    bool dtx, crc_ok;
    float rssi, signal, noise, ta;
};

std::array<unsigned, 14> pucch_gold_bytes(unsigned seed, unsigned skip, unsigned count);
bool pucch_long_supported(const cuphyPucchUciPrm_t &uci, PucchF4Occ occ = {});
PucchLongResult pucch_decode_long(const PucchLongTables &tables, unsigned slot, unsigned hop_id,
                                  const cuphyPucchUciPrm_t &uci, std::span<const IQ> iq, unsigned list_size, PucchF4Occ occ = {});
