/* SPDX-License-Identifier: Apache-2.0 */
#include "tx.hpp"

#include "args.h"
#include "pdsch_args.h"
#include "vx_spawn2.h"

#include <bit>
#include <cmath>
#include <fstream>
#include <mutex>
#include <stdexcept>

namespace aerial_pdsch_stage_context {
CpuIndex blockIdx;
alignas(16) std::uint32_t cpu_local_words[68 * 11];
}

void pdsch_encoder_0(txenc_args_t &, unsigned);
void pdsch_encoder_1(txenc_args_t &, unsigned);
void pdsch_encoder_2(txenc_args_t &, unsigned);
void pdsch_encoder_3(txenc_args_t &, unsigned);
void pdsch_mapper_0(pdsch_vortex_args_t &, unsigned);
void pdsch_mapper_1(pdsch_vortex_args_t &, unsigned);
void pdsch_mapper_2(pdsch_vortex_args_t &, unsigned);

namespace aerial::pdsch {
namespace {
constexpr unsigned Words = (27600 + 31) / 32;
std::mutex kernel_mutex;

template<size_t n>
void read_table(const std::filesystem::path &path, std::array<uint32_t, n> &table)
{
    std::ifstream file(path, std::ios::binary);
    if (!file.read(reinterpret_cast<char *>(table.data()), sizeof(table)) || file.peek() != EOF)
        throw std::runtime_error("Invalid PDSCH table " + path.string());
}

constexpr auto crc_table(uint32_t poly)
{
    std::array<uint32_t, 256> table{};
    for (unsigned i = 0; i < table.size(); ++i) {
        uint32_t r = i << 16;
        for (unsigned bit = 0; bit < 8; ++bit)
            r = ((r << 1) & 0xffffffu) ^ ((r >> 23) ? poly : 0u);
        table[i] = r;
    }
    return table;
}

uint64_t addr(const void *p)
{
    return reinterpret_cast<uintptr_t>(p);
}
} // namespace

Tables load_tables(const std::filesystem::path &directory)
{
    Tables tables;
    read_table(directory / "table.bin", tables.graph);
    read_table(directory / "gold_lut.bin", tables.gold);
    if (tables.graph.front() != 0 || tables.graph[46] != 316)
        throw std::runtime_error("Invalid BG1 row boundaries");
    for (unsigned row = 1; row <= 46; ++row)
        if (tables.graph[row] < tables.graph[row - 1] || tables.graph[row] > 316)
            throw std::runtime_error("Invalid BG1 row order");
    for (unsigned edge = 0; edge < 316; ++edge)
        if (tables.graph[47 + edge] >= 68 || tables.graph[47 + 316 + edge] >= 352)
            throw std::runtime_error("Invalid BG1 column or lift");
    return tables;
}

void transmit(const Tables &tables, const Config &c, std::span<const uint8_t> payload,
              std::span<uint32_t> grid)
{
    if (payload.size() != PayloadBytes || grid.size() != GridSamples * (c.packed_fp16 ? 1 : 2)
        || c.slot >= 20 || c.start_symbol > 1
        || std::popcount(c.dmrs_mask) != 3 || (c.dmrs_mask & ~(0x1fffu << c.start_symbol))
        || c.dmrs_id > 65535 || c.scid > 1 || c.rnti > 65535 || c.data_id > 1023 || c.rv > 3
        || !std::isfinite(c.beta_data) || !std::isfinite(c.beta_dmrs)
        || c.beta_data <= 0 || c.beta_dmrs <= 0)
        throw std::invalid_argument("Unsupported PDSCH TX configuration");

    constexpr auto crc_a = crc_table(0x864cfbu);
    constexpr auto crc_b = crc_table(0x800063u);
    constexpr uint32_t serial_crc_factor = 1;
    std::array<uint32_t, 1860 / 4> tb;
    std::array<uint32_t, 2 * 968 / 4> cb;
    std::array<uint32_t, 2 * 68 * 11> code;
    std::array<uint32_t, Words> bits, scrambled;
    std::array<float, 2 * 3 * 300> dmrs;
    const std::lock_guard lock(kernel_mutex);
    txenc_args_t enc{addr(payload.data()), addr(tb.data()), addr(crc_a.data()), addr(&serial_crc_factor)};
    pdsch_encoder_0(enc, 1);
    enc = {addr(tb.data()), addr(cb.data()), addr(crc_b.data()), addr(&serial_crc_factor)};
    pdsch_encoder_1(enc, 2);
    enc = {addr(cb.data()), addr(code.data()), addr(tables.graph.data()), 0};
    pdsch_encoder_2(enc, 2);
    if (c.rv == 0) {
        enc = {addr(code.data()), addr(bits.data()), 0, 0};
        pdsch_encoder_3(enc, Words);
    } else {
        // BG1/Z352 circular buffer after puncturing the first two columns.
        constexpr unsigned z = 352, n = 68, filler = 280, kp = 7464, e = 13800;
        constexpr unsigned usable = (n - 2) * z - filler;
        constexpr std::array<unsigned, 4> offset{0, 17 * z, 33 * z, 56 * z};
        const unsigned k0 = offset[c.rv] - (offset[c.rv] >= kp - 2 * z ? filler : 0);
        bits.fill(0);
        for (unsigned i = 0; i < 2 * e; ++i) {
            const unsigned local = i % e;
            unsigned pos = (k0 + local / 4 + local % 4 * (e / 4)) % usable + 2 * z;
            pos += pos >= kp ? filler : 0;
            const unsigned word = i / e * n * (z / 32) + pos / 32;
            bits[i / 32] |= ((code[word] >> (pos % 32)) & 1u) << (i % 32);
        }
    }

    pdsch_vortex_args_t map{addr(bits.data()), addr(tables.gold.data()), addr(scrambled.data()),
                           c.slot, c.dmrs_id, c.scid, c.dmrs_mask, c.start_symbol, 13, c.packed_fp16,
                           (c.rnti << 15) + c.data_id, c.beta_data, c.beta_dmrs};
    pdsch_mapper_2(map, Words);
    map.p0 = addr(tables.gold.data());
    map.p1 = addr(dmrs.data());
    pdsch_mapper_0(map, 57);
    map.p0 = addr(dmrs.data());
    map.p1 = addr(scrambled.data());
    map.p2 = addr(grid.data());
    pdsch_mapper_1(map, 13 * 600);
}
}
