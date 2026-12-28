/* SPDX-License-Identifier: Apache-2.0 */
#pragma once

#include "../cuphy-cpu/uci_decoder.hpp"

#include <cuphy_api.h>
#include <array>
#include <span>
#include <vector>

struct Buffers;

struct PuschUci {
    enum Segment { ack, csi1, csi2, count };
    std::array<unsigned, count> lengths{};
    std::array<unsigned, count> beta{};
    unsigned alpha = 0;
    bool has_data = true;
    unsigned code_rate = 0;
    struct Csi2Report {
        cuphyCalcCsi2SizePrm_t fields;
        std::span<const uint16_t> sizes;
    };
    std::vector<Csi2Report> csi2_reports;
};

struct PuschUciResult {
    std::array<UciDecodeResult, PuschUci::count> segments;
    unsigned sch_bits = 0;
};

bool configure_pusch_uci(PuschUci &, const cuphyUciOnPuschPrm_t &,
                         const std::vector<std::vector<uint16_t>> &maps, bool has_data, unsigned code_rate);
PuschUciResult receive_pusch_uci(Buffers &, const PuschUci &, unsigned list);
void copy_pusch_uci(const PuschUci &, const PuschUciResult &, cuphyPuschDataOut_t &);
