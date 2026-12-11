/* SPDX-License-Identifier: Apache-2.0
 * Serial RISC-V CPU integration for the Aerial 26-2 notebook PHY kernels.
 * The stage interfaces and test assets come from the Aerial-Vortex port.
 */
#include "vx_spawn2.h"
#include "args.h"
#include "profile.h"
#ifdef AERIAL_PUSCH_OFDM
#include "../transforms/fft.h"
#endif

#include <array>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

CpuIndex blockIdx;
#ifdef AERIAL_PUSCH_OFDM
alignas(16) std::uint32_t cpu_local_words[512];
#else
alignas(16) std::uint32_t cpu_local_words[CB + 2];
#endif

using Stage = void (*)(arg_t &, unsigned);
#define DECLARE(n) void stage_##n(arg_t &, unsigned);
DECLARE(0) DECLARE(1) DECLARE(2) DECLARE(3) DECLARE(4) DECLARE(5) DECLARE(6)
DECLARE(7) DECLARE(8) DECLARE(9) DECLARE(10) DECLARE(11) DECLARE(12)
DECLARE(13) DECLARE(14) DECLARE(15) DECLARE(16)
#undef DECLARE
constexpr std::array<Stage, 17> stages = {stage_0, stage_1, stage_2, stage_3,
    stage_4, stage_5, stage_6, stage_7, stage_8, stage_9, stage_10, stage_11,
    stage_12, stage_13, stage_14, stage_15, stage_16};
constexpr unsigned GW = (G + 31) / 32;
constexpr unsigned filter = FILTER_IN * 6;

#ifndef AERIAL_PUSCH_OFDM
struct IQ { float r, i; };
#endif
struct Buffers {
    std::array<uint8_t, A / 8> payload, recovered;
    std::array<uint32_t, CB * KB * W> cb;
    std::array<uint32_t, CB * N * W> code, code_ref;
    std::array<uint32_t, CB * 4 * W> parity;
    std::array<uint32_t, GW> bits;
    std::array<IQ, NP> dmrs;
    std::array<IQ, NS * CARRIER> grid, grid_ref;
    std::array<uint32_t, NR * NS * F> iq;
    std::array<IQ, NR * NP> ls;
    std::array<IQ, NR * F> h;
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
    std::array<float, NR * 2 + 1> metric_partial;
    std::array<float, NR + 10> metrics;
    uint32_t crc;
};

template<class T, size_t n>
static void read_exact(const std::string &dir, const char *name, std::array<T, n> &value)
{
    const std::string path = dir + "/" + name;
    FILE *file = std::fopen(path.c_str(), "rb");
    if (!file || std::fread(value.data(), sizeof(T), n, file) != n || std::fgetc(file) != EOF) {
        std::fprintf(stderr, "Invalid fixture %s, expected %zu bytes\n", path.c_str(), n * sizeof(T));
        std::exit(2);
    }
    std::fclose(file);
}

template<class T, size_t n>
static void write_exact(const std::string &dir, const char *name, const std::array<T, n> &value)
{
    const std::string path = dir + "/" + name;
    FILE *file = std::fopen(path.c_str(), "wb");
    if (!file) {
        std::perror(path.c_str());
        std::exit(2);
    }
    const size_t count = std::fwrite(value.data(), sizeof(T), n, file);
    if (std::fclose(file) != 0 || count != n) {
        std::fprintf(stderr, "Failed to write %s\n", path.c_str());
        std::exit(2);
    }
}

static uint64_t cycles()
{
#if defined(__riscv)
    uint64_t count;
    asm volatile ("rdcycle %0" : "=r"(count) :: "memory");
    return count;
#else
    return 0;
#endif
}

static uint64_t call(unsigned stage, unsigned work_items, unsigned rv,
                     std::initializer_list<const void *> pointers, unsigned slot = 0,
                     bool new_data = true)
{
    arg_t args{{}, slot, 1234, 0, 41, 0, 12, rv, new_data, 0};
    unsigned i = 0;
    for (const void *address : pointers)
        args.p[i++] = reinterpret_cast<uintptr_t>(address);
    const uint64_t begin = cycles();
    stages[stage](args, work_items);
    return cycles() - begin;
}

/* Convert the finite channel samples to the documented packed FP16 IQ input. */
static uint16_t to_half(float value)
{
    const uint32_t bits = std::bit_cast<uint32_t>(value);
    const unsigned sign = (bits >> 16) & 0x8000u;
    const int exp = int((bits >> 23) & 255u) - 127;
    const unsigned mantissa = bits & 0x7fffffu;
    if (exp > 15)
        return sign | 0x7c00u | ((exp == 128 && mantissa) ? 0x0200u : 0);
    if (exp < -25)
        return sign;
    const unsigned shift = exp < -14 ? unsigned(-exp - 1) : 13u;
    const unsigned sig = mantissa | (exp < -14 ? 0x800000u : 0);
    const unsigned rounded = (sig + (1u << (shift - 1)) - 1u + ((sig >> shift) & 1u)) >> shift;
    return sign | (exp < -14 ? rounded : (unsigned(exp + 15) << 10) + rounded);
}

static double channel(Buffers &b)
{
    const IQ gain[2] = {{.82f, .13f}, {.70f, -.23f}};
    static_assert(NR == 2);
    double max_error = 0;
#ifdef AERIAL_PUSCH_OFDM
    const unsigned n = std::bit_ceil(std::max(F, 128u));
    std::vector<uint32_t> prefix(NS, n * 9 / 128);
    prefix[0] = n * 11 / 128;
    std::vector<IQ> active(NS * F);
    for (unsigned s = 0; s < NS; ++s)
        std::copy_n(b.grid.data() + s * CARRIER, F, active.data() + s * F);
    const auto tx_wave = aerial::ofdm_tx(active, n, F, prefix);
#endif
    for (unsigned r = 0; r < NR; ++r) {
        const auto g = gain[r];
#ifdef AERIAL_PUSCH_OFDM
        auto rx_wave = tx_wave;
        for (auto &sample : rx_wave)
            sample = {sample.r * g.r - sample.i * g.i, sample.r * g.i + sample.i * g.r};
        const auto rx_grid = aerial::ofdm_rx(rx_wave, n, F, prefix);
#endif
        for (unsigned s = 0; s < NS; ++s)
            for (unsigned f = 0; f < F; ++f) {
                const auto tx = b.grid[s * CARRIER + f];
                const IQ reference{tx.r * g.r - tx.i * g.i, tx.r * g.i + tx.i * g.r};
#ifdef AERIAL_PUSCH_OFDM
                const IQ received = rx_grid[s * F + f];
                max_error = std::max(max_error, magnitude(difference(received, reference)));
#else
                const IQ received = reference;
#endif
                const auto re = to_half(received.r);
                const auto im = to_half(received.i);
                b.iq[(r * NS + s) * F + f] = uint32_t(re) | (uint32_t(im) << 16);
            }
    }
#ifdef AERIAL_PUSCH_OFDM
    std::printf("OFDM_BRIDGE fft=%u symbols=%u grid_max_error=%.9g\n", n, NS, max_error);
#endif
    return max_error;
}

static uint64_t receive(Buffers &b, unsigned rv, unsigned slot, bool new_data = true)
{
    const uint64_t start = cycles();
    call(3, (NP + 15) / 16, rv, {b.gold.data(), b.dmrs.data()}, slot);
    call(5, NR * NP, rv, {b.iq.data(), b.dmrs.data(), b.ls.data()}, slot);
    call(6, NR * F, rv, {b.ls.data(), b.wfreq.data(), b.shift.data(), b.unshift.data(), b.h.data()}, slot);
    call(7, NR, rv, {b.iq.data(), b.dmrs.data(), b.h.data(), b.noise.data()}, slot);
    call(8, RE, rv, {b.iq.data(), b.h.data(), b.noise.data(), b.raw.data()}, slot);
    call(9, GW, rv, {b.raw.data(), b.gold.data(), b.llr.data()}, slot);
    call(10, CB * N * Z, rv, {b.llr.data(), b.app.data(), b.soft.data()}, slot, new_data);
    call(11, CB, rv, {b.app.data(), b.msg.data(), b.table.data(), b.hard.data(), b.stats.data()}, slot);
    call(12, 1, rv, {b.hard.data(), b.recovered.data(), &b.crc, b.crc_table.data()}, slot);
    return cycles() - start;
}

static unsigned payload_errors(const std::array<uint8_t, A / 8> &a,
                               const std::array<uint8_t, A / 8> &b)
{
    unsigned errors = 0;
    for (unsigned i = 0; i < a.size(); ++i)
        errors += std::popcount(unsigned(a[i] ^ b[i]));
    return errors;
}

static void check_capture(Buffers &b, const std::string &dir)
{
    std::array<uint8_t, A / 8> reference, cuda;
    std::array<uint32_t, 1> slot, cuda_crc;
    read_exact(dir, "payload.bin", reference);
    read_exact(dir, "cuda-payload.bin", cuda);
    read_exact(dir, "slot.bin", slot);
    read_exact(dir, "cuda-crc.bin", cuda_crc);
    read_exact(dir, "iq.bin", b.iq);
    const uint64_t elapsed = receive(b, 0, slot[0]);
    // A fading capture can contain errors on either receiver. Compare the
    // recovered payloads and CRCs without treating agreement as a pass criterion.
    std::printf("CAPTURE slot=%u tb_bits=%u cpu_payload_errors=%u cuda_payload_errors=%u output_bit_mismatches=%u cpu_crc=%u cuda_crc=%u rx_cycles=%llu\n",
                slot[0], A, payload_errors(b.recovered, reference), payload_errors(cuda, reference),
                payload_errors(b.recovered, cuda), b.crc, cuda_crc[0],
                static_cast<unsigned long long>(elapsed));
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        std::fprintf(stderr, "Usage: %s NOTEBOOK_ASSET_DIR [--capture-only|--rv0-only] [CUDA_IQ_CAPTURE_DIR ...]\n"
                             "       %s NOTEBOOK_ASSET_DIR --decode-iq CAPTURE_DIR SLOT RESULT_FILE [TRACE_DIR]\n", argv[0], argv[0]);
        return 2;
    }
    const bool decode_iq = argc > 2 && !std::strcmp(argv[2], "--decode-iq");
    const bool capture_only = argc > 2 && !std::strcmp(argv[2], "--capture-only");
    const bool rv0_only = argc > 2 && !std::strcmp(argv[2], "--rv0-only");
    if ((capture_only && argc < 4) || (decode_iq && argc != 6 && argc != 7))
        return 2;
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    const std::string dir = argv[1];
    static Buffers b{};
    if (!capture_only && !decode_iq) {
        read_exact(dir, "reference-payload.bin", b.payload);
        read_exact(dir, "reference-code.bin", b.code_ref);
        read_exact(dir, "reference-rm.bin", b.rate_ref);
    }
    read_exact(dir, "table.bin", b.table);
    read_exact(dir, "gold_lut.bin", b.gold);
    read_exact(dir, "wfreq.bin", b.wfreq);
    read_exact(dir, "shift.bin", b.shift);
    read_exact(dir, "unshift.bin", b.unshift);
    constexpr uint32_t mask = (1u << TBCRC) - 1;
    constexpr uint32_t poly = TBCRC == 16 ? 0x1021u : 0x864cfbu;
    for (unsigned i = 0; i < b.crc_table.size(); ++i) {
        uint32_t crc = i << (TBCRC - 8);
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = ((crc << 1) & mask) ^ ((crc >> (TBCRC - 1)) ? poly : 0);
        b.crc_table[i] = crc;
    }

    if (decode_iq) {
        unsigned slot = 0;
        const char *end = argv[4] + std::strlen(argv[4]);
        const auto parsed = std::from_chars(argv[4], end, slot);
        if (parsed.ec != std::errc{} || parsed.ptr != end || slot >= 20) {
            std::fprintf(stderr, "Invalid 30 kHz PUSCH slot: %s\n", argv[4]);
            return 2;
        }
        read_exact(argv[3], "iq.bin", b.iq);
        const auto elapsed = receive(b, 0, slot);
        FILE *output = std::fopen(argv[5], "wb");
        if (!output) {
            std::perror(argv[5]);
            return 2;
        }
        // Wire format: one CRC status byte (0 = pass), then the decoded TB.
        const bool written = std::fputc(b.crc != 0, output) != EOF
                          && std::fwrite(b.recovered.data(), 1, b.recovered.size(), output) == b.recovered.size();
        if (std::fclose(output) != 0 || !written) {
            std::fprintf(stderr, "Failed to write complete PUSCH result to %s\n", argv[5]);
            return 2;
        }
        if (argc == 7) {
            const std::string trace = argv[6];
            write_exact(trace, "dmrs.bin", b.dmrs);
            write_exact(trace, "ls.bin", b.ls);
            write_exact(trace, "channel.bin", b.h);
            write_exact(trace, "noise.bin", b.noise);
            write_exact(trace, "demapper.bin", b.raw);
            write_exact(trace, "llr.bin", b.llr);
            write_exact(trace, "stats.bin", b.stats);
        }
        std::printf("XSAI_PUSCH slot=%u tb_bytes=%zu crc_status=%u crc_remainder=%u rx_cycles=%llu\n",
                    slot, b.recovered.size(), b.crc != 0, b.crc, static_cast<unsigned long long>(elapsed));
        return 0;
    }

    unsigned errors = 0;
    const unsigned replay_count = capture_only ? 0 : rv0_only ? 1 : 4;
    for (unsigned rv = 0; rv < replay_count; ++rv) {
        const std::string reference = rv ? "reference-grid-rv" + std::to_string(rv) + ".bin" : "reference-grid.bin";
        read_exact(dir, reference.c_str(), b.grid_ref);
        const uint64_t tx_start = cycles();
        call(0, CB, rv, {b.payload.data(), b.cb.data(), b.crc_table.data()});
        call(1, CB * N * W, rv, {b.cb.data(), b.code.data(), b.table.data()});
        call(13, CB * 4 * W, rv, {b.code.data(), b.parity.data()});
        call(14, CB * M * W, rv, {b.code.data(), b.parity.data(), b.table.data()});
        call(2, GW, rv, {b.code.data(), b.gold.data(), b.bits.data()});
        call(3, (NP + 15) / 16, rv, {b.gold.data(), b.dmrs.data()});
        call(4, NS * CARRIER, rv, {b.dmrs.data(), b.bits.data(), b.grid.data()});
        const uint64_t tx_cycles = cycles() - tx_start;

        unsigned code_errors = 0, grid_errors = 0, llr_errors = 0, bit_errors = 0, syndrome = 0;
        for (unsigned i = 0; i < b.code.size(); ++i)
            code_errors += std::popcount(b.code[i] ^ b.code_ref[i]);
        for (unsigned i = 0; i < b.grid.size(); ++i)
            grid_errors += b.grid[i].r != b.grid_ref[i].r || b.grid[i].i != b.grid_ref[i].i;
        const double channel_error = channel(b);
        // An RV0 new transmission initializes the soft buffer. The following
        // versions are retransmissions of the same TB and combine into it.
        const bool new_data = rv == 0;
        const uint64_t rx_cycles = receive(b, rv, 0, new_data);
        if (rv == 0) {
            for (unsigned i = 0; i < G; ++i)
                llr_errors += (b.llr[i] < 0) != b.rate_ref[i];
        }
        bit_errors = payload_errors(b.payload, b.recovered);
        for (unsigned cb = 0; cb < CB; ++cb)
            syndrome += b.stats[2 * cb + 1];
        call(15, NR * 2 + 1, rv, {b.iq.data(), b.h.data(), b.noise.data(), b.metric_partial.data()});
        call(16, NR + 1, rv, {b.metric_partial.data(), b.metrics.data(), b.noise.data()});
        unsigned bad_metrics = 0;
        for (float metric : b.metrics)
            bad_metrics += !std::isfinite(metric);
        std::printf("PUSCH rb=%u rv=%u ndi=%u tb_bits=%u code_bit_errors=%u grid_errors=%u llr_sign_errors=%u payload_errors=%u crc=%u syndrome=%u nonfinite_metrics=%u tx_cycles=%llu rx_cycles=%llu\n",
                    RB, rv, unsigned(new_data), A, code_errors, grid_errors, llr_errors, bit_errors, b.crc, syndrome,
                    bad_metrics, static_cast<unsigned long long>(tx_cycles), static_cast<unsigned long long>(rx_cycles));
        errors += code_errors + grid_errors + llr_errors + bit_errors + (b.crc != 0) + syndrome + bad_metrics +
                  (channel_error > 2e-6);
    }
    for (int i = capture_only || rv0_only ? 3 : 2; i < argc; ++i)
        check_capture(b, argv[i]);
    std::puts(errors ? "FAILED" : "PASSED");
    return errors != 0;
}
