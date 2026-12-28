/* SPDX-License-Identifier: Apache-2.0 */
#include "gold.hpp"
#include "fronthaul-iq.hpp"
#include "../../transforms/fft.h"
#include "../../kernels/pusch/args.h"
#include "../../notebook/vx_spawn2.h"
#include "profile.h"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace aerial_msg4_coding {
CpuIndex blockIdx;
alignas(16) uint32_t cpu_local_words[2];
}

namespace aerial_link_fft_context {
CpuIndex blockIdx;
alignas(16) uint32_t cpu_local_words[512];
}

void msg4_coding_0(arg_t &, unsigned);
void msg4_coding_1(arg_t &, unsigned);
void msg4_coding_2(arg_t &, unsigned);
void msg4_coding_9(arg_t &, unsigned);
void msg4_coding_10(arg_t &, unsigned);
void msg4_coding_11(arg_t &, unsigned);
void msg4_coding_12(arg_t &, unsigned);
void msg4_coding_13(arg_t &, unsigned);
void msg4_coding_14(arg_t &, unsigned);

namespace {
using aerial::offline::Gold;

constexpr unsigned First = AERIAL_PUSCH_FIRST_SYMBOL, Symbols = AERIAL_PUSCH_SYMBOL_COUNT;
constexpr unsigned Dmrs = AERIAL_PUSCH_DMRS_MASK, Words = (G + 31) / 32;
constexpr unsigned Fft = std::bit_ceil(F);
constexpr float Qpsk = .707106781186547f;
static_assert(QM == 2 && CB == 1 && TBCRC == 16 && BG == 2 && F == 12 * RB);
static_assert(NS == 14 && Symbols && First + Symbols <= NS);
static_assert(Dmrs && (Dmrs & ~(((1u << Symbols) - 1) << First)) == 0);
static_assert(RE == (Symbols - std::popcount(Dmrs)) * F);

using Payload = std::array<uint8_t, A / 8>;
using Identity = std::array<uint8_t, 6>;
using Grid = std::vector<IQ>;
using Stage = void (*)(arg_t &, unsigned);
enum class Feedback : unsigned { ack = 0, nack = 1, dtx = 2 };

struct Grant {
    unsigned sfn, slot, rnti, bwp_start, rb_start, data_id, dmrs_id, scid;
};

struct Decode {
    Payload payload{};
    uint32_t crc = UINT32_MAX;
    unsigned iterations = 0, syndrome = UINT32_MAX;
};

constexpr auto crc16_table()
{
    std::array<uint32_t, 256> table{};
    for (unsigned i = 0; i < table.size(); ++i) {
        uint32_t crc = i << 8;
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = ((crc << 1) & 0xffffu) ^ ((crc >> 15) ? 0x1021u : 0);
        table[i] = crc;
    }
    return table;
}
constexpr auto CrcTable = crc16_table();

template<size_t Size>
std::array<uint32_t, Size> read_table(const std::filesystem::path &path)
{
    std::array<uint32_t, Size> result;
    std::ifstream file(path, std::ios::binary);
    if (!file.read(reinterpret_cast<char *>(result.data()), sizeof(result)) || file.peek() != EOF)
        throw std::runtime_error("Invalid Msg4 coding table " + path.string());
    return result;
}

unsigned number(std::string_view input, int base = 10)
{
    unsigned value;
    const auto end = input.data() + input.size();
    const auto parsed = std::from_chars(input.data(), end, value, base);
    if (parsed.ec != std::errc{} || parsed.ptr != end)
        throw std::invalid_argument("Invalid Msg4 numeric argument");
    return value;
}

template<size_t Size>
std::array<uint8_t, Size> from_hex(std::string_view input)
{
    if (input.size() != 2 * Size)
        throw std::invalid_argument("Invalid Msg4 input length");
    std::array<uint8_t, Size> output;
    for (unsigned i = 0; i < Size; ++i)
        output[i] = number(input.substr(2 * i, 2), 16);
    return output;
}

void call(Stage stage, unsigned items, const Grant &grant, std::initializer_list<const void *> buffers)
{
    arg_t args{{}, grant.slot, grant.rnti, grant.data_id, grant.dmrs_id, grant.scid, 12, 0, 1, 0};
    unsigned i = 0;
    for (const auto *buffer : buffers)
        args.p[i++] = reinterpret_cast<uintptr_t>(buffer);
    stage(args, items);
}

bool pilot_symbol(unsigned symbol) { return Dmrs & (1u << symbol); }

float qpsk(unsigned bit) { return bit ? -Qpsk : Qpsk; }

Gold pilot_sequence(const Grant &grant, unsigned symbol)
{
    const uint32_t seed = ((1ull << 17) * (NS * grant.slot + symbol + 1) * (2 * grant.dmrs_id + 1)
                           + 2 * grant.dmrs_id + grant.scid) & 0x7fffffffu;
    Gold gold(seed);
    // refPoint=0, so the first DMRS chip is indexed from CRB 0.
    for (unsigned i = 0; i < 12 * (grant.bwp_start + grant.rb_start); ++i)
        gold.next();
    return gold;
}

Grid transmit(const Payload &tb, const Grant &grant, const uint32_t *graph, const uint32_t *gold,
              bool corrupt_crc)
{
    std::array<uint32_t, KB * W> cb;
    std::array<uint32_t, N * W> code;
    std::array<uint32_t, 4 * W> parity;
    std::array<uint32_t, Words> bits;
    call(msg4_coding_0, 1, grant, {tb.data(), cb.data(), CrcTable.data()});
    if (corrupt_crc) {
        const unsigned in_column = A % Z;
        cb[(A / Z) * W + in_column / 32] ^= 1u << (in_column % 32);
    }
    call(msg4_coding_1, N * W, grant, {cb.data(), code.data(), graph});
    call(msg4_coding_13, 4 * W, grant, {code.data(), parity.data()});
    call(msg4_coding_14, M * W, grant, {code.data(), parity.data(), graph});
    call(msg4_coding_2, Words, grant, {code.data(), gold, bits.data()});

    Grid grid(Symbols * F);
    unsigned bit = 0;
    for (unsigned s = First; s < First + Symbols; ++s) {
        auto chip = pilot_sequence(grant, s);
        for (unsigned k = 0; k < F; ++k) {
            auto &out = grid[(s - First) * F + k];
            if (pilot_symbol(s)) {
                // Port 1000 uses even REs. CDM groups without data reserve the odd REs.
                if ((k % 2) == 0)
                    out = {qpsk(chip.next()), qpsk(chip.next())};
            } else {
                const auto pair = bits[bit / 32] >> (bit % 32);
                out = {qpsk(pair & 1u), qpsk((pair >> 1) & 1u)};
                bit += 2;
            }
        }
    }
    return grid;
}

Grid simulate_iq(const Grid &grid)
{
    // Downconvert the scheduled subband. The DMRS sequence retains the CRB offset.
    const std::vector<uint32_t> prefix(Symbols, Fft * 9 / 128);
    auto wave = aerial::ofdm_tx(grid, Fft, F, prefix);
    constexpr IQ gain{.82f, .19f};
    for (auto &v : wave)
        v = {gain.r * v.r - gain.i * v.i, gain.i * v.r + gain.r * v.i};
    return aerial::ofdm_rx(wave, Fft, F, prefix);
}

Decode receive(const Grid &grid, const Grant &grant, const uint32_t *graph, const uint32_t *gold)
{
    IQ h{};
    for (unsigned s = First; s < First + Symbols; ++s) {
        if (!pilot_symbol(s))
            continue;
        auto chip = pilot_sequence(grant, s);
        for (unsigned k = 0; k < F; k += 2) {
            const IQ expected{qpsk(chip.next()), qpsk(chip.next())};
            const auto y = grid[(s - First) * F + k];
            h.r += expected.r * y.r + expected.i * y.i;
            h.i += expected.r * y.i - expected.i * y.r;
        }
    }
    Decode result;
    const float scale = float(std::popcount(Dmrs) * F / 2);
    h = {h.r / scale, h.i / scale};
    const float power = h.r * h.r + h.i * h.i;
    if (!(power > 1e-8f))
        return result;

    std::array<float, G> raw, llr;
    unsigned bit = 0;
    for (unsigned s = First; s < First + Symbols; ++s) {
        if (pilot_symbol(s))
            continue;
        for (unsigned k = 0; k < F; ++k) {
            const auto y = grid[(s - First) * F + k];
            raw[bit++] = (20.f / power) * (h.r * y.r + h.i * y.i);
            raw[bit++] = (20.f / power) * (h.r * y.i - h.i * y.r);
        }
    }
    std::vector<float> app(N * Z), soft(N * Z), messages(NNZ * Z);
    std::vector<uint8_t> hard(N * Z);
    std::array<uint32_t, 2> stats{};
    call(msg4_coding_9, Words, grant, {raw.data(), gold, llr.data()});
    call(msg4_coding_10, N * Z, grant, {llr.data(), app.data(), soft.data()});
    call(msg4_coding_11, 1, grant, {app.data(), messages.data(), graph, hard.data(), stats.data()});
    call(msg4_coding_12, 1, grant, {hard.data(), result.payload.data(), &result.crc, CrcTable.data()});
    result.iterations = stats[0];
    result.syndrome = stats[1];
    return result;
}

int run(int argc, char **argv)
{
    if (argc != 12 && argc != 13)
        throw std::invalid_argument("Expected ASSETS SFN SLOT RNTI BWP_START RB_START DATA_ID DMRS_ID SCID TX_HEX ID_HEX [bad-crc]");
    const std::filesystem::path assets(argv[1]);
    const Grant grant{number(argv[2]), number(argv[3]), number(argv[4]), number(argv[5]), number(argv[6]),
                      number(argv[7]), number(argv[8]), number(argv[9])};
    if (grant.sfn >= 1024 || grant.slot >= 20 || !grant.rnti || grant.rnti > UINT16_MAX
        || grant.bwp_start > 273 - RB || grant.rb_start > 273 - RB - grant.bwp_start
        || grant.data_id > 1023 || grant.dmrs_id > UINT16_MAX || grant.scid > 1)
        throw std::invalid_argument("Unsupported Msg4 PDSCH grant");
    const auto tb = from_hex<Payload{}.size()>(argv[10]);
    const bool connected = std::string_view(argv[11]) == "--dedicated";
    const auto identity = connected ? Identity{} : from_hex<Identity{}.size()>(argv[11]);
    if (argc == 13 && std::string_view(argv[12]) != "bad-crc")
        throw std::invalid_argument("Invalid Msg4 test fault");
    const auto graph = read_table<M + 1 + 2 * NNZ>(assets / "table.bin");
    const auto gold = read_table<2 * Words>(assets / "gold_lut.bin");
    using aerial::offline::FronthaulIq;
    using aerial::offline::IqDirection;
    FronthaulIq ru;
    const auto grid = transmit(tb, grant, graph.data(), gold.data(), argc == 13);
    const auto ru_grid = ru.transfer(IqDirection::downlink, grant.sfn, grant.slot, 0, First, Symbols,
                                     grant.bwp_start + grant.rb_start, grid);
    const auto iq = simulate_iq(ru_grid);
    std::printf("SCF_FH_IQ sfn=%u slot=%u direction=dl packets=%llu\n", grant.sfn, grant.slot,
                static_cast<unsigned long long>(ru.packets(IqDirection::downlink)));
    const auto got = receive(iq, grant, graph.data(), gold.data());
    const bool good_crc = got.crc == 0 && got.syndrome == 0;
    const bool same_identity = !connected && good_crc && got.payload[0] == 0x3e &&
        std::equal(identity.begin(), identity.end(), got.payload.begin() + 1);
    // A decoded TB with another UE's contention identity must not trigger an ACK.
    const auto feedback = good_crc ? ((connected || same_identity) ? Feedback::ack : Feedback::dtx) : Feedback::nack;
    const char *label = connected ? "SCF_CONNECTED_DL" : "SCF_MSG4";
    std::printf("%s_IQ sfn=%u slot=%u rnti=%u fft=%u rb=%u+%u symbols=%u+%u "
                "crc=%u syndrome=%u iterations=%u identity=%s\n",
                label, grant.sfn, grant.slot, grant.rnti, Fft, grant.bwp_start + grant.rb_start, RB, First, Symbols,
                got.crc, got.syndrome, got.iterations,
                connected ? "dedicated" : same_identity ? "match" : good_crc ? "mismatch" : "unchecked");
    std::printf("%s_PHY_TB ", label);
    for (const auto value : got.payload)
        std::printf("%02x", unsigned(value));
    std::printf("\n%s_UE_HARQ %u\n", label, unsigned(feedback));
    return 0;
}
} // namespace

int main(int argc, char **argv)
{
    try {
        return run(argc, argv);
    } catch (const std::exception &error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 2;
    }
}
