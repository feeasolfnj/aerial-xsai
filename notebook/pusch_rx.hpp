/* SPDX-License-Identifier: Apache-2.0 */
#pragma once
#include "profile.h"
#include "../kernels/pusch/slot-layout.hpp"
#ifdef AERIAL_PUSCH_OFDM
#include "../transforms/fft.h"
#endif
#include <array>
#include <cstdint>
#include <string>

constexpr unsigned GW = (G + 31) / 32;
constexpr unsigned filter = FILTER_IN * 6;

#ifndef AERIAL_PUSCH_OFDM
struct IQ { float r, i; };
#endif
struct PuschScrambling {
    unsigned rnti = 1234;
    unsigned data_id = 0;
    unsigned dmrs_id = 41;
    unsigned scid = 0;
};

struct Buffers {
    std::array<uint8_t, A / 8> payload, recovered;
    std::array<uint32_t, CB * KB * W> cb;
    std::array<uint32_t, CB * N * W> code, code_ref;
    std::array<uint32_t, CB * 4 * W> parity;
    std::array<uint32_t, GW> bits;
    std::array<IQ, NP * pusch_slot::DmrsSymbols.size()> dmrs;
    std::array<IQ, NS * CARRIER> grid, grid_ref;
    std::array<uint32_t, NR * NS * F> iq;
    std::array<IQ, NR * NP * pusch_slot::DmrsSymbols.size()> ls;
    std::array<IQ, NR * F * pusch_slot::DmrsSymbols.size()> h;
    std::array<float, NR * 2> noise;
    std::array<float, G> raw, llr;
    std::array<uint8_t, G> rate_ref;
    std::array<float, CB * N * Z> app, soft;
    std::array<float, CB * NNZ * Z> msg;
    std::array<uint8_t, CB * N * Z> hard;
    std::array<uint32_t, CB * 2> stats;
    std::array<uint32_t, M + 1 + NNZ * 2> table;
    std::array<uint32_t, GW * 2> gold;
    std::array<float, 3 * filter * (filter + 1)> wfreq;
    std::array<IQ, filter> shift;
    std::array<IQ, 2 * filter + 1> unshift;
    std::array<uint32_t, 256> crc_table;
    std::array<float, NR * pusch_slot::DmrsSymbols.size() * 2 + 1> metric_partial;
    std::array<float, NR * pusch_slot::DmrsSymbols.size() + 10> metrics;
    uint32_t crc;
    PuschScrambling scrambling{};
};

bool load_rx_assets(Buffers &buffers, const std::string &directory);
void demodulate_pusch(Buffers &buffers, unsigned rv, unsigned slot);
void decode_pusch_ulsch(Buffers &buffers, unsigned rv, unsigned slot, bool new_data, unsigned coded_bits);
uint64_t receive(Buffers &buffers, unsigned rv, unsigned slot, bool new_data = true);
uint64_t transmit(Buffers &buffers, unsigned rv, unsigned slot);
double synthesize_pusch_iq(Buffers &buffers);
