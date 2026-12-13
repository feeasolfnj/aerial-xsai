/* SPDX-License-Identifier: Apache-2.0 */
#include "../phy_test.h"
#include "kernels/decoder/args.h"
#include "kernels/estimation/args.h"
#include "kernels/measurement/args.h"
#include "kernels/q15/args.h"
#include "kernels/symbol/args.h"

extern "C" {
#include "../encoder.h"
}

#include <array>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string_view>

#ifdef AERIAL_GEM5_PROFILE
extern "C" void m5_exit(uint64_t);
#endif

#define STAGE(prefix, number, args) void prefix##_stage_##number(args &, unsigned)

STAGE(decoder, 0, decode_args_t);
STAGE(decoder, 1, decode_args_t);
STAGE(decoder, 2, decode_args_t);
STAGE(decoder, 3, decode_args_t);
STAGE(front, 0, frontend_args_t);
STAGE(front, 4, frontend_args_t);
STAGE(front, 5, frontend_args_t);
STAGE(front, 6, frontend_args_t);
STAGE(symbol, 0, symbol_args_t);
STAGE(symbol, 1, symbol_args_t);
STAGE(symbol, 2, symbol_args_t);
STAGE(symbol, 3, symbol_args_t);
STAGE(symbol, 4, symbol_args_t);
STAGE(measurement, 0, MeasureArg);
STAGE(measurement, 1, MeasureArg);
STAGE(measurement, 2, MeasureArg);
STAGE(measurement, 3, MeasureArg);
STAGE(q15, 0, FftArg);
STAGE(q15, 1, FftArg);
STAGE(q15, 2, FftArg);
#undef STAGE
void llr16qam(const int16_t *, const int16_t *, int16_t *, unsigned);

namespace {
namespace fs = std::filesystem;

struct Count {
    uint64_t cycles = 0;
    uint64_t instructions = 0;
};

Count count()
{
    Count result;
#if defined(__riscv)
    asm volatile("rdcycle %0\n\trdinstret %1" : "=r"(result.cycles), "=r"(result.instructions) :: "memory");
#endif
    return result;
}

void print_count(const char *tag, const char *stage, Count value)
{
    std::printf("%s name=%s cycles=%llu instructions=%llu\n", tag, stage,
                static_cast<unsigned long long>(value.cycles),
                static_cast<unsigned long long>(value.instructions));
}

struct Measurement {
    Count total;

    template <class Function>
    void stage(const char *name, Function function)
    {
#ifdef AERIAL_GEM5_PROFILE
        m5_exit(0); // The gem5 controller resets statistics before this stage.
#endif
        const auto start = count();
        function();
        const auto end = count();
#ifdef AERIAL_GEM5_PROFILE
        m5_exit(0); // Snapshot before printing counters or checking results.
#endif
        const Count delta{end.cycles - start.cycles, end.instructions - start.instructions};
        total.cycles += delta.cycles;
        total.instructions += delta.instructions;
        print_count("STAGE", name, delta);
    }
};

template <class T>
std::vector<T> load(const fs::path &dir, const char *name, size_t count)
{
    Fixture file((dir / (std::string(name) + ".bin")).c_str());
    auto values = file.read<T>(count);
    file.finish();
    return values;
}

template <class T>
uint64_t addr(const T *pointer)
{
    return reinterpret_cast<uintptr_t>(pointer);
}

template <class T>
void verify(const fs::path &dir, const char *field, const T *actual, size_t size)
{
    const auto expected = load<T>(dir, field, size);
    for (size_t i = 0; i < size; ++i)
        if (actual[i] != expected[i])
            throw std::runtime_error(std::string(field) + " differs at index " + std::to_string(i));
}

void verify_float(const fs::path &dir, const char *field, const float *actual,
                  size_t size, float absolute, float relative)
{
    const auto expected = load<float>(dir, field, size);
    for (size_t i = 0; i < size; ++i)
        if (!std::isfinite(actual[i]) || !std::isfinite(expected[i]) ||
            std::abs(actual[i] - expected[i]) > absolute + relative * std::abs(expected[i]))
            throw std::runtime_error(std::string(field) + " differs at index " + std::to_string(i) +
                                     " actual=" + std::to_string(actual[i]) +
                                     " expected=" + std::to_string(expected[i]));
}

void verify_half(const fs::path &dir, const char *field, const std::vector<uint32_t> &actual)
{
    const auto expected = load<uint32_t>(dir, field, actual.size());
    for (size_t i = 0; i < actual.size(); ++i) {
        const uint32_t significant = (actual[i] | expected[i]) & 0x7fff7fff;
        const uint32_t low_mask = (significant & 0xffff) ? 0xffff : 0x7fff;
        const uint32_t high_mask = (significant >> 16) ? 0xffff0000 : 0x7fff0000;
        if ((actual[i] ^ expected[i]) & (low_mask | high_mask))
            throw std::runtime_error(std::string(field) + " differs at word " + std::to_string(i));
    }
}

Count dlsch(const fs::path &fixture)
{
    const auto dir = fixture / "encoder/dlsch/seed20261022";
    const auto table = load<ldpc_table>(fixture / "encoder/ldpc", "table", 1);
    const auto input = load<uint8_t>(dir, "raw", DLSCH_TB_BYTES);
    uint8_t tb[DLSCH_TB_BYTES];
    uint32_t cb[2][LDPC_K * LDPC_WORDS];
    uint32_t code[LDPC_N * LDPC_WORDS];
    uint32_t punctured[2][LDPC_PUNCTURED_WORDS];
    uint32_t output[DLSCH_OUT_WORDS];
    Measurement measure;
    measure.stage("input_preparation", [&] { aerial_prepare_tb(input.data(), tb); });
    verify(dir, "prepared", tb, std::size(tb));
    measure.stage("tb_crc", [&] { aerial_append_tb_crc(tb); });
    verify(dir, "tb", tb, std::size(tb));
    measure.stage("segmentation_cb_crc", [&] { aerial_segment_tb(tb, cb); });
    verify(dir, "cb", reinterpret_cast<const uint8_t *>(&cb), sizeof(cb));
    measure.stage("ldpc_encode_puncture", [&] {
        for (unsigned i = 0; i < 2; ++i) {
            aerial_ldpc_encode(cb[i], table.data(), code);
            std::copy_n(code + 2 * LDPC_WORDS, LDPC_PUNCTURED_WORDS, punctured[i]);
        }
    });
    verify(dir, "ldpc", reinterpret_cast<const uint8_t *>(&punctured), sizeof(punctured));
    measure.stage("rate_match_interleave", [&] {
        for (unsigned i = 0; i < 2; ++i)
            aerial_rate_match_cb(punctured[i], output + i * DLSCH_E / 32);
    });
    verify(dir, "final", output, std::size(output));
    return measure.total;
}

Count decoder(const fs::path &dir)
{
    constexpr unsigned z = 384, bits = 16136, kprime = 8104, e = 15000;
    constexpr unsigned parity_edges = 316, cb_values = 68 * z, block_count = 2;
    const auto input = load<float>(dir, "llr", block_count * e);
    const auto table = load<uint32_t>(dir, "table", 47 + 2 * parity_edges);
    std::vector<float> app(block_count * cb_values), messages(block_count * parity_edges * z);
    std::vector<uint8_t> hard(block_count * cb_values), tb(block_count * (kprime - 24)), out(bits / 8);
    std::array<uint32_t, block_count * 2> stats{};
    std::array<uint32_t, block_count> cb_crc{};
    uint32_t tb_crc = ~0u;
    const uint32_t crc_factor = 1;  // One CPU participant processes the entire block.
    decode_args_t args{addr(input.data()), addr(app.data()), 0, 0, 0, 0, z, bits, kprime, e, 4, 5, 1.f};
    Measurement measure;
    measure.stage("rate_recovery", [&] { decoder_stage_0(args, block_count * cb_values); });
    verify(dir, "rate", app.data(), app.size());
    args.p0 = addr(app.data());
    args.p1 = addr(messages.data());
    args.p2 = addr(table.data());
    args.p3 = addr(hard.data());
    args.p4 = addr(stats.data());
    measure.stage("ldpc_decode", [&] { decoder_stage_1(args, block_count); });
    verify(dir, "hard", hard.data(), hard.size());
    if (stats != std::array<uint32_t, 4>{1, 0, 1, 0})
        throw std::runtime_error("Unexpected LDPC iterations or syndrome");
    args.p0 = addr(hard.data());
    args.p1 = addr(tb.data());
    args.p2 = addr(cb_crc.data());
    args.p3 = addr(&crc_factor);
    measure.stage("cb_crc", [&] { decoder_stage_2(args, block_count); });
    args.p0 = addr(tb.data());
    args.p1 = addr(out.data());
    args.p2 = addr(&tb_crc);
    measure.stage("tb_crc_and_pack", [&] { decoder_stage_3(args, 1); });
    verify(dir, "payload", out.data(), out.size());
    if (tb_crc || cb_crc[0] || cb_crc[1])
        throw std::runtime_error("CB or TB CRC failed");
    std::puts("CHECK payload_bits=16136 cb0_iterations=1 cb1_iterations=1 crc_errors=0");
    return measure.total;
}

Count estimation(const fs::path &dir)
{
    constexpr unsigned tones = 600, pilots = 300;
    const auto input = load<uint32_t>(dir, "rx", 14 * 1272);
    const auto gold = load<uint32_t>(dir, "gold_lut", 38);
    const auto weights = load<float>(dir, "wfreq", 3 * 24 * 25);
    const auto shift = load<float>(dir, "shift", 2 * 24);
    const auto unshift = load<float>(dir, "unshift", 2 * 49);
    std::vector<float> dmrs(2 * 3 * pilots), ls(2 * pilots), channel(2 * tones);
    std::array<float, 2> noise{};
    frontend_args_t args{addr(gold.data()), addr(dmrs.data()), 0, 0, 0, 0, 0, 41, 0, 40435753};
    Measurement measure;
    measure.stage("rx_dmrs", [&] { front_stage_0(args, 3 * 19); });
    verify(dir, "dmrs", dmrs.data(), dmrs.size());
    args.p0 = addr(input.data());
    args.p1 = addr(dmrs.data());
    args.p2 = addr(ls.data());
    measure.stage("rx_ls_estimate", [&] { front_stage_4(args, pilots); });
    verify_float(dir, "ls", ls.data(), ls.size(), 1e-6f, 1e-6f);
    args.p0 = addr(ls.data());
    args.p1 = addr(weights.data());
    args.p2 = addr(shift.data());
    args.p3 = addr(unshift.data());
    args.p4 = addr(channel.data());
    measure.stage("rx_wfreq4_interp", [&] { front_stage_5(args, tones); });
    verify_float(dir, "hest", channel.data(), channel.size(), 3e-6f, 3e-6f);
    print_count("SUBTOTAL", "without_noise", measure.total);
    args.p0 = addr(input.data());
    args.p1 = addr(dmrs.data());
    args.p2 = addr(channel.data());
    args.p3 = addr(noise.data());
    measure.stage("rx_noise_estimate", [&] { front_stage_6(args, 1); });
    verify_float(dir, "noise_est", noise.data(), noise.size(), 1e-7f, 0.003f);
    return measure.total;
}

Count symbol(const fs::path &dir)
{
    constexpr unsigned tones = 600, full_re = 13 * tones, valid_re = 6900;
    constexpr unsigned llrs = 4 * valid_re, gold_words = (llrs + 31) / 32;
    constexpr uint32_t seed = (1234u << 15) + 41;
    const auto input = load<uint32_t>(dir, "rx", 14 * 1272);
    const auto channel = load<float>(dir, "h", 2 * tones);
    const auto gold = load<uint32_t>(dir, "gold_lut", 2 * gold_words);
    std::vector<float> coefficients(3 * tones), raw(llrs), final(llrs);
    std::vector<uint32_t> padded(full_re * 4, ~0u), compact(valid_re * 4, ~0u);
    symbol_args_t args{addr(padded.data()), addr(compact.data()), 0, 0, 1, seed};
    Measurement measure;
    measure.stage("output_buffer_clear", [&] { symbol_stage_0(args, full_re * 4); });
    if (std::any_of(padded.begin(), padded.end(), [](uint32_t x) { return x; }) ||
        std::any_of(compact.begin(), compact.end(), [](uint32_t x) { return x; }))
        throw std::runtime_error("Symbol output clear failed");
    args = {addr(channel.data()), addr(coefficients.data()), 0, 0, 1, seed};
    measure.stage("equalizer_coefficients", [&] { symbol_stage_1(args, tones); });
    verify_float(dir, "coef_strict", coefficients.data(), coefficients.size(), 0, 0);
    args = {addr(input.data()), addr(coefficients.data()), addr(padded.data()), addr(compact.data()), 1, seed};
    measure.stage("equalize_llr_fused", [&] { symbol_stage_2(args, full_re); });
    verify_half(dir, "padded_strict", padded);
    verify_half(dir, "compact_strict", compact);
    args = {addr(compact.data()), addr(raw.data()), 0, 0, 1, seed};
    measure.stage("llr_layout_and_fp32", [&] { symbol_stage_3(args, valid_re); });
    verify_float(dir, "raw_strict", raw.data(), raw.size(), 0, 0);
    args = {addr(raw.data()), addr(final.data()), addr(gold.data()), 0, 1, seed};
    measure.stage("gold_descramble", [&] { symbol_stage_4(args, gold_words); });
    verify_float(dir, "final_strict", final.data(), final.size(), 0, 0);
    std::puts("CHECK output_llrs=27600");
    return measure.total;
}

Count measurement(const fs::path &dir)
{
    constexpr unsigned fft = 2048, carrier_rb = 106, jobs = 14;
    const auto rx = load<uint32_t>(dir, "rx", 14 * fft);
    const auto channel = load<uint32_t>(dir, "channel", fft);
    const auto noise = load<uint32_t>(dir, "noise", carrier_rb);
    const auto previous = load<uint32_t>(dir, "previous", 2);
    const auto db = load<uint32_t>(dir, "db", 256);
    std::array<float, jobs * 10> partial{};
    std::array<uint32_t, jobs> energy{};
    std::array<uint32_t, 3> antenna{};
    std::array<int32_t, 4> output{};
    MeasureArg args{{}, {1, 1, fft, carrier_rb, 0, 50, 0, 13, 0, 1412, 0}, {1.f}};
    Measurement measure;
    args.p[0] = addr(rx.data());
    args.p[1] = addr(channel.data());
    args.p[2] = addr(partial.data());
    args.p[3] = addr(energy.data());
    measure.stage("energy_partial", [&] { measurement_stage_0(args, jobs * 8); });
    measure.stage("energy_reduce", [&] { measurement_stage_1(args, jobs); });
    args.p[0] = addr(energy.data());
    args.p[1] = addr(noise.data());
    args.p[2] = addr(previous.data());
    args.p[3] = addr(antenna.data());
    measure.stage("antenna_power_noise", [&] { measurement_stage_2(args, 1); });
    args.p[0] = addr(db.data());
    args.p[1] = addr(antenna.data());
    args.p[2] = addr(output.data());
    measure.stage("rssi_cqi", [&] { measurement_stage_3(args, 1); });
    verify(dir, "energy", energy.data(), energy.size());
    verify(dir, "antenna", antenna.data(), antenna.size());
    verify(dir, "output", output.data(), output.size());
    return measure.total;
}

Count llr(const fs::path &dir)
{
    constexpr unsigned positions = 600;
    const auto iq = load<int16_t>(dir, "xsai-rx", 608 * 2);
    const auto magnitude = load<int16_t>(dir, "xsai-param", 608 * 2);
    std::array<int16_t, 4 * positions> output{};
    Measurement measure;
    measure.stage("llr_16qam", [&] { llr16qam(iq.data(), magnitude.data(), output.data(), positions); });
    verify(dir, "xsai-ref", output.data(), output.size());
    return measure.total;
}

Count transform(const fs::path &dir, bool inverse)
{
    constexpr unsigned points = 2048;
    const auto input = load<uint32_t>(dir, "input", points);
    const auto twiddle = load<uint32_t>(dir, "q15-twiddle", points / 2);
    const auto reverse = load<uint32_t>(dir, "q15-rev", points);
    std::array<uint32_t, points> intermediate{}, output{};
    FftArg args{{addr(input.data()), addr(twiddle.data()), addr(reverse.data()), addr(intermediate.data())},
                {unsigned(inverse), 1, 1}, {}};
    Measurement measure;
    measure.stage("tile_fft_256", [&] { q15_stage_0(args, 8); });
    args.p[0] = addr(intermediate.data());
    measure.stage("width_512_1024", [&] { q15_stage_1(args, 512); });
    args.p[2] = addr(output.data());
    measure.stage("width_2048_scale", [&] { q15_stage_2(args, 1024); });
    verify(dir, inverse ? "idft" : "dft", output.data(), output.size());
    return measure.total;
}

Count run(std::string_view module, const fs::path &fixtures)
{
    if (module == "encoding") return dlsch(fixtures);
    const auto aligned = fixtures / "aligned";
    if (module == "decoder50") return decoder(aligned / "decoder");
    if (module == "estimation") return estimation(aligned / "estimation");
    if (module == "symbol") return symbol(aligned / "symbol");
    if (module == "measurement") return measurement(aligned / "measurement");
    if (module == "llr") return llr(aligned / "llr");
    if (module == "dft" || module == "idft") return transform(aligned / "q15", module == "idft");
    throw std::invalid_argument("Unknown module " + std::string(module));
}
}  // namespace

int main(int argc, char **argv)
{
    if (argc != 3) {
        std::fprintf(stderr, "Usage: %s MODULE FIXTURE_ROOT\n", argv[0]);
        return 2;
    }
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    try {
        const auto measured = run(argv[1], argv[2]);
        print_count("BENCH", argv[1], measured);
        std::puts("PASSED");
        return 0;
    } catch (const std::exception &error) {
        std::fprintf(stderr, "%s: %s\n", argv[1], error.what());
        return 1;
    }
}
