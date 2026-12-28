/* SPDX-License-Identifier: Apache-2.0 */
#include "access.hpp"
#include "dci.hpp"
#include "dci-tables.hpp"
#include "gold.hpp"
#include "harq.hpp"
#include "prach_tables.hpp"
#define AERIAL_CONTROL_EXTERNAL_IQ
#include "../../kernels/control/args.h"
#undef AERIAL_CONTROL_EXTERNAL_IQ

#include <algorithm>
#include <bit>
#include <complex>
#include <cstdio>
#include <numbers>
#include <stdexcept>

void pdcch_stage_2(Arg &, unsigned);
void pdcch_stage_3(Arg &, unsigned);
void pdcch_stage_4(Arg &, unsigned);
void pdcch_stage_5(Arg &, unsigned);
void pdcch_stage_6(Arg &, unsigned);

namespace aerial::offline::access {
namespace {
constexpr unsigned SsbStart = 2, SsbTone = 72, SsbBlock = 0;
constexpr unsigned SequenceLength = 139, PrachFft = 256, Kbar = 2;
constexpr unsigned UlRiv = 106 * (RB - 1), Msg3Delta = 3, RrcTransaction = 2;
// Aerial PBCH payload interleaver, as used by control/downlink.py.
constexpr std::array<unsigned, 32> PbchInterleave{28,0,31,30,7,29,25,27,5,8,24,9,10,11,12,13,
                                                 1,4,3,14,15,16,17,2,26,18,19,20,21,22,6,23};
constexpr uint32_t PbchUnmasked = 0x01000041;
constexpr float Qpsk = .7071067811865475f;
using Complex = std::complex<float>;

constexpr auto m_sequence(std::array<unsigned, 7> initial, unsigned tap)
{
    std::array<unsigned, 127> bits{};
    std::ranges::copy(initial, bits.begin());
    for (unsigned i = 0; i < 120; ++i)
        bits[i + 7] = bits[i] ^ bits[i + tap];
    return bits;
}
constexpr auto Pss = m_sequence({0, 1, 1, 0, 1, 1, 1}, 4);
constexpr auto Sss0 = m_sequence({1, 0, 0, 0, 0, 0, 0}, 4);
constexpr auto Sss1 = m_sequence({1, 0, 0, 0, 0, 0, 0}, 1);

int pss(unsigned n2, unsigned k) { return 1 - 2 * int(Pss[(k + 43 * n2) % 127]); }
int sss(unsigned n1, unsigned n2, unsigned k)
{
    return (1 - 2 * int(Sss0[(k + 15 * (n1 / 112) + 5 * n2) % 127]))
        * (1 - 2 * int(Sss1[(k + n1 % 112) % 127]));
}

template<class Method>
void pbch_resource(unsigned pci, unsigned time, unsigned tone, unsigned stride, Method callback)
{
    for (unsigned s = 1; s <= 3; ++s)
        for (unsigned k = 0; k < 240; ++k)
            if (s != 2 || k < 48 || k >= 192)
                callback((time + s) * stride + tone + k, k % 4 == pci % 4);
}

uint32_t pbch_pilot_seed(unsigned pci, unsigned ssb)
{
    return (1u << 11) * (ssb + 1) * (pci / 4 + 1) + (1u << 6) * (ssb + 1) + pci % 4;
}

Complex qpsk(Gold &source) { return {source.next() ? -Qpsk : Qpsk, source.next() ? -Qpsk : Qpsk}; }

void skip(Gold &gold, unsigned bits)
{
    while (bits--)
        gold.next();
}

uint32_t deinterleave(std::span<const uint8_t> bits)
{
    uint32_t value = 0;
    for (unsigned i = 0; i < 32; ++i)
        value |= uint32_t(bits[i]) << (31 - PbchInterleave[i]);
    return value;
}

std::optional<unsigned> acquire_mib(SlotId at, std::span<const IQ> grid, uint32_t *decoded_word = nullptr)
{
    float best = 0;
    unsigned time = 0, tone = 0, n2 = 0;
    for (unsigned s = 0; s + 4 <= 14; ++s) {
        std::array<double, DlTones + 1> power{};
        for (unsigned k = 0; k < DlTones; ++k) {
            const auto v = grid[s * DlTones + k];
            power[k + 1] = power[k] + double(v.r) * v.r + double(v.i) * v.i;
        }
        for (unsigned k0 = 0; k0 + 240 <= DlTones; ++k0) {
            // Cauchy–Schwarz bounds any 127-tone PSS correlation by the window energy.
            if (128 * (power[k0 + 183] - power[k0 + 56]) < std::max(best, 100.f))
                continue;
            for (unsigned id = 0; id < 3; ++id) {
                Complex acc{};
                for (unsigned k = 0; k < 127; ++k) {
                    const auto v = grid[s * DlTones + k0 + 56 + k];
                    acc += Complex(v.r, v.i) * float(pss(id, k));
                }
                if (std::norm(acc) > best) {
                    best = std::norm(acc);
                    time = s; tone = k0; n2 = id;
                }
            }
        }
    }
    if (best < 100)
        return std::nullopt;
    unsigned n1 = 0;
    best = 0;
    for (unsigned id = 0; id < 336; ++id) {
        Complex acc{};
        for (unsigned k = 0; k < 127; ++k) {
            const auto v = grid[(time + 2) * DlTones + tone + 56 + k];
            acc += Complex(v.r, v.i) * float(sss(id, n2, k));
        }
        if (std::norm(acc) > best) {
            best = std::norm(acc);
            n1 = id;
        }
    }
    const unsigned pci = 3 * n1 + n2;
    unsigned block = 0;
    Complex channel{};
    for (unsigned i = 0; i < 8; ++i) {
        Gold dmrs(pbch_pilot_seed(pci, i));
        Complex acc{};
        pbch_resource(pci, time, tone, DlTones, [&](unsigned pos, bool pilot) {
            if (pilot)
                acc += Complex(grid[pos].r, grid[pos].i) * std::conj(qpsk(dmrs));
        });
        if (std::norm(acc) > std::norm(channel)) {
            block = i;
            channel = acc;
        }
    }
    if (std::norm(channel) < 100)
        return std::nullopt;
    Gold coded(pci);
    skip(coded, (block % 4) * 864);
    std::array<float, 864> llr{};
    unsigned index = 0;
    pbch_resource(pci, time, tone, DlTones, [&](unsigned pos, bool pilot) {
        if (!pilot) {
            const auto v = Complex(grid[pos].r, grid[pos].i) * std::conj(channel);
            llr[index++] = coded.next() ? -v.real() : v.real();
            llr[index++] = coded.next() ? -v.imag() : v.imag();
        }
    });
    auto message = dci::decode_dl_polar(llr, dci_tables::pbch_place, dci_tables::pbch_mapping, 32, std::nullopt);
    if (!message)
        return std::nullopt;
    Gold payload(pci);
    skip(payload, 29 * ((deinterleave(*message) >> 5) & 3));
    for (unsigned i = 0; i < message->size(); ++i)
        if (!(PbchUnmasked >> i & 1u))
            (*message)[i] ^= payload.next();
    const uint32_t word = deinterleave(*message);
    const uint8_t mib[]{uint8_t(word >> 24), uint8_t(word >> 16), uint8_t(word >> 8)};
    unsigned high = 0;
    if (!xsai_mib_decode(mib, &high) || (high << 4 | ((word >> 4) & 15)) != at.frame)
        return std::nullopt;
    if (decoded_word)
        *decoded_word = word;
    return pci;
}

pdsch::Config dl_config(SlotId at, unsigned rnti)
{
    return {at.slot, dci::DlStart, dci::DlDmrs, Pci, 0, rnti, Pci, 1.f, 1.f, false};
}

std::vector<IQ> references(const xsai_rach_config &cfg)
{
    const auto ncs = prach_tables::NCS_15kplus[cfg.zcz];
    const unsigned roots = 63 / (SequenceLength / ncs) + 1;
    std::vector<IQ> refs;
    refs.reserve(roots * SequenceLength);
    for (unsigned row = 0; row < roots; ++row) {
        const auto u = prach_tables::logIdx2u_139[(cfg.root + row) % (SequenceLength - 1)];
        std::vector<IQ> zc(SequenceLength);
        for (unsigned k = 0; k < SequenceLength; ++k) {
            const double angle = -std::numbers::pi * ((u * k * (k + 1)) % (2 * SequenceLength)) / SequenceLength;
            zc[k] = {float(std::cos(angle)), float(std::sin(angle))};
        }
        const auto freq = dft(zc, false); // The existing DFT is unitary.
        refs.insert(refs.end(), freq.begin(), freq.end());
    }
    return refs;
}

bool valid_profile(const xsai_rach_config &cfg)
{
    return cfg.index == Cell.index && cfg.root < SequenceLength - 1 && cfg.zcz < 16
        && prach_tables::NCS_15kplus[cfg.zcz] && !cfg.frequency && cfg.downlink_slots == 5
        && cfg.uplink_slots == 15 && cfg.msg3_k2 == 3;
}

SlotId add_slots(SlotId at, unsigned delay)
{
    return {((at.index() + delay) / 20) % 1024, (at.index() + delay) % 20};
}

std::optional<unsigned> check_rar(const DlPayload &tb, unsigned preamble)
{
    if (tb[0] != (0x40 | preamble))
        return std::nullopt;
    uint64_t value = 0;
    for (unsigned i = 1; i < 8; ++i)
        value = (value << 8) | tb[i];
    const auto grant = unsigned((value >> 16) & ((1u << 27) - 1));
    if (grant >> 12 != UlRiv || ((grant >> 8) & 15) || ((grant >> 4) & 15) != MCS)
        return std::nullopt;
    const unsigned rnti = value & 0xffffu;
    return rnti ? std::optional<unsigned>(rnti) : std::nullopt;
}

bool check_msg4(const DlPayload &tb, const ContentionId &identity)
{
    return tb[0] == 0x3e && std::ranges::equal(identity, std::span(tb).subspan(1, 6))
        && tb[7] == 0 && tb[8] && xsai_check_setup(&tb[9], tb[8], RrcTransaction);
}

uint64_t address(const void *p) { return reinterpret_cast<uintptr_t>(p); }
} // namespace

unsigned ra_rnti(SlotId occasion) { return 1 + 14 * occasion.slot; }

static std::vector<uint32_t> broadcast_ssb_word(SlotId at, unsigned pci, uint32_t word)
{
    Gold payload(pci);
    skip(payload, 29 * ((at.frame >> 1) & 3));
    std::array<uint8_t, 32> message{};
    for (unsigned i = 0; i < 32; ++i)
        message[i] = ((word >> (31 - PbchInterleave[i])) & 1u) ^ ((PbchUnmasked >> i & 1u) ? 0 : payload.next());
    const auto bits = dci::encode_dl_polar(message, dci_tables::pbch_place, dci_tables::pbch_mapping, std::nullopt);
    std::vector<uint32_t> grid(2 * pdsch::GridSamples);
    const auto set = [&grid](unsigned pos, Complex value) {
        grid[2 * pos] = std::bit_cast<uint32_t>(value.real());
        grid[2 * pos + 1] = std::bit_cast<uint32_t>(value.imag());
    };
    Gold pilot(pbch_pilot_seed(pci, SsbBlock)), scramble(pci);
    unsigned index = 0;
    pbch_resource(pci, SsbStart, SsbTone, pdsch::Carrier, [&](unsigned pos, bool is_pilot) {
        if (is_pilot) {
            set(pos, qpsk(pilot));
        } else {
            const float re = (bits[index++] ^ scramble.next()) ? -Qpsk : Qpsk;
            const float im = (bits[index++] ^ scramble.next()) ? -Qpsk : Qpsk;
            set(pos, {re, im});
        }
    });
    for (unsigned k = 0; k < 127; ++k) {
        set(SsbStart * pdsch::Carrier + SsbTone + 56 + k, float(pss(pci % 3, k)));
        set((SsbStart + 2) * pdsch::Carrier + SsbTone + 56 + k, float(sss(pci / 3, pci % 3, k)));
    }
    return grid;
}

std::vector<uint32_t> broadcast_ssb(SlotId at)
{
    std::array<uint8_t, 3> mib{};
    if (!xsai_mib_encode(at.frame, mib.data()))
        throw std::runtime_error("MIB UPER encoding failed");
    const uint32_t word = (uint32_t(mib[0]) << 24) | (uint32_t(mib[1]) << 16) | (uint32_t(mib[2]) << 8)
        | ((at.frame & 15) << 4);
    return broadcast_ssb_word(at, Pci, word);
}

bool broadcast_mib_iq(SlotId at, uint32_t mib, unsigned kssb, unsigned pci, uint64_t &packets)
{
    if (at.slot || pci >= 1008 || kssb >= 32 || mib >= (1u << 24))
        return false;
    const uint32_t word = (mib << 8) | ((at.frame & 15) << 4) | ((kssb >> 4) << 2);
    constexpr unsigned tones = 240, symbols = 4, fft = 256;
    const auto encoded = broadcast_ssb_word(at, pci, word);
    std::vector<IQ> subband(symbols * tones);
    for (unsigned s = 0; s < symbols; ++s)
        for (unsigned k = 0; k < tones; ++k) {
            const unsigned source = 2 * ((SsbStart + s) * pdsch::Carrier + SsbTone + k);
            subband[s * tones + k] = {std::bit_cast<float>(encoded[source]), std::bit_cast<float>(encoded[source + 1])};
        }
    FronthaulIq ru;
    const auto sections = ru.transfer(IqDirection::downlink, at.frame, at.slot, 0, SsbStart, symbols,
                                      SsbTone / 12, subband);
    const std::vector<uint32_t> prefix(symbols, fft * 9 / 128);
    auto wave = ofdm_tx(sections, fft, tones, prefix);
    for (auto &sample : wave)
        sample = {.73f * sample.r - .29f * sample.i, .29f * sample.r + .73f * sample.i};
    const auto iq = ofdm_rx(wave, fft, tones, prefix);
    std::vector<IQ> grid(14 * DlTones);
    for (unsigned s = 0; s < symbols; ++s)
        std::copy_n(iq.begin() + s * tones, tones, grid.begin() + (SsbStart + s) * DlTones + SsbTone);
    packets = ru.packets(IqDirection::downlink);
    uint32_t decoded = 0;
    const auto cell = acquire_mib(at, grid, &decoded);
    return cell == pci && decoded == word;
}

std::vector<uint32_t> broadcast_data(CpuPhy &phy, SlotId at, unsigned rnti, DlPayload &tb)
{
    auto grid = phy.downlink(dl_config(at, rnti), tb);
    const bool dedicated = rnti == TcRnti;
    const auto dci = dedicated ? dci::downlink(0, rnti)
        : dci::common_downlink(rnti, rnti == SiRnti ? dci::Search::system_information : dci::Search::random_access);
    dci::transmit(at, dci, dedicated ? rnti : 0, grid);
    return grid;
}

PrachIq short_prach(const xsai_rach_config &cfg, unsigned preamble)
{
    const auto refs = references(cfg);
    const unsigned ncs = prach_tables::NCS_15kplus[cfg.zcz], zone = SequenceLength / ncs;
    std::vector<IQ> samples(PrachTones * PrachRepetitions);
    for (unsigned k = 0; k < SequenceLength; ++k) {
        const auto r = refs[preamble / zone * SequenceLength + k];
        const auto angle = float(2 * std::numbers::pi * k
                                 * (double((preamble % zone) * ncs) / SequenceLength - 2.0 / PrachFft));
        const auto x = Complex(r.r, r.i) * std::polar(1.f, angle);
        for (unsigned j = 0; j < PrachRepetitions; ++j)
            samples[j * PrachTones + Kbar + k] = {x.real(), x.imag()};
    }
    const std::vector<uint32_t> prefix(PrachRepetitions, PrachFft * 9 / 128);
    auto wave = ofdm_tx(samples, PrachFft, PrachTones, prefix);
    for (auto &iq : wave) {
        const auto x = Complex(iq.r, iq.i) * Complex(.77f, .26f);
        iq = {x.real(), x.imag()};
    }
    const auto rx = ofdm_rx(wave, PrachFft, PrachTones, prefix);
    PrachIq result;
    std::ranges::copy(rx, result.begin());
    return result;
}

std::optional<PreambleReport> detect_preamble(const xsai_rach_config &cfg, const PrachIq &iq)
{
    const auto refs = references(cfg);
    const unsigned roots = refs.size() / SequenceLength;
    std::array<IQ, PrachFft / 2> twiddle;
    for (unsigned i = 0; i < twiddle.size(); ++i) {
        const auto angle = 2 * std::numbers::pi * i / PrachFft;
        twiddle[i] = {float(std::cos(angle)), float(std::sin(angle))};
    }
    std::vector<IQ> fft(roots * PrachFft);
    std::array<Pdp, 64> pdp, average;
    std::array<uint32_t, 65> detected;
    float rssi, metrics[4];
    Arg a{};
    const unsigned v[]{SequenceLength, PrachFft, PrachTones, 1, roots, PrachRepetitions, 1,
                        Kbar, 8, prach_tables::NCS_15kplus[cfg.zcz]};
    std::ranges::copy(v, a.v);
    a.p[0] = address(iq.data()); a.p[1] = address(refs.data()); a.p[2] = address(fft.data());
    pdcch_stage_2(a, fft.size());
    a.p[0] = address(fft.data()); a.p[1] = address(twiddle.data());
    pdcch_stage_3(a, roots);
    a.p[1] = address(pdp.data());
    pdcch_stage_4(a, pdp.size());
    a.p[0] = address(iq.data()); a.p[1] = address(&rssi);
    pdcch_stage_5(a, 1);
    a.p[0] = address(pdp.data()); a.p[2] = address(average.data()); a.p[3] = address(detected.data());
    a.p[4] = address(metrics);
    a.f[0] = 12;
    pdcch_stage_6(a, 1);
    if (detected[0] != 1) {
        std::fprintf(stderr, "PRACH detection count=%u rssi=%g threshold=%g", detected[0], rssi, metrics[3]);
        for (unsigned i = 0; i < detected[0] && i < 64; ++i)
            std::fprintf(stderr, " %u:%g", detected[i + 1], average[detected[i + 1]].peak);
        std::fputc('\n', stderr);
    }
    if (detected[0] != 1)
        return std::nullopt;
    const auto &peak = average[detected[1]];
    const auto ta = unsigned(std::max(peak.loc, 0) + 1) / 2;
    const auto power = unsigned(std::max(0l, std::lround(140000. + 10000. * std::log10(peak.peak))));
    return PreambleReport{detected[1], ta, power};
}

DlPayload sib1()
{
    DlPayload tb{};
    if (!xsai_sib1_encode(&Cell, tb.data(), tb.size()))
        throw std::runtime_error("SIB1 UPER encoding failed");
    return tb;
}

DlPayload rar(unsigned preamble, unsigned ta, uint16_t temporary_rnti)
{
    DlPayload tb{};
    tb[0] = 0x40 | preamble;
    constexpr unsigned grant = (UlRiv << 12) | (MCS << 4) | (1 << 1);
    const uint64_t value = uint64_t(ta & 0xfffu) << 43 | uint64_t(grant) << 16 | temporary_rnti;
    for (unsigned i = 0; i < 7; ++i)
        tb[i + 1] = value >> (48 - 8 * i);
    return tb;
}

std::optional<ContentionId> read_msg3(const Decoded<UlPayload> &tb)
{
    if (tb.crc || tb.payload[0] != 0x34 || !xsai_check_setup_request(&tb.payload[1]) || tb.payload[7] != 0x3f)
        return std::nullopt;
    ContentionId id;
    std::copy_n(tb.payload.begin() + 1, id.size(), id.begin());
    return id;
}

DlPayload msg4(const ContentionId &identity)
{
    DlPayload tb{};
    tb[0] = 0x3e;
    std::ranges::copy(identity, tb.begin() + 1);
    const auto len = xsai_setup(RrcTransaction, &tb[9], 127);
    if (!len)
        throw std::runtime_error("RRCSetup UPER encoding failed");
    tb[8] = len;
    tb[9 + len] = 0x3f;
    return tb;
}

std::optional<DlPayload> Mac::receive(SlotId at, const fapi::Batch &messages)
{
    if (at == PrachSlot && !sent_rar_) {
        const auto detected = fapi::read_rach(at, Pci, messages);
        if (!detected)
            return std::nullopt;
        sent_rar_ = true;
        return rar((*detected)[0], (*detected)[1], TcRnti);
    }
    if (at == Msg3Slot && sent_rar_ && !sent_setup_) {
        const auto data = fapi::read_uplink(at, {0x3000, TcRnti, 0, 0, 1}, messages);
        const auto identity = data ? read_msg3(*data) : std::nullopt;
        if (!identity)
            return std::nullopt;
        sent_setup_ = true;
        return msg4(*identity);
    }
    return std::nullopt;
}

bool Ue::downlink(SimulatedUe &phy, const SimulatedRu &ru, SlotId at, const std::vector<uint32_t> &grid)
{
    const auto iq = ru.downlink(at, grid);
    if (state_ == State::searching) {
        const auto pci = acquire_mib(at, iq);
        if (!pci || *pci != Pci)
            return false;
        pci_ = *pci;
        state_ = State::have_mib;
        return true;
    }
    unsigned rnti;
    dci::Search search;
    switch (state_) {
    case State::have_mib: rnti = SiRnti; search = dci::Search::system_information; break;
    case State::sent_prach: rnti = ra_rnti_; search = dci::Search::random_access; break;
    case State::sent_msg3: rnti = temporary_rnti_; search = dci::Search::ue; break;
    default: return false;
    }
    const auto control = dci::receive(at, dci::DlCce, rnti, iq, search);
    if (!control.grant)
        return false;
    auto cfg = dl_config(at, rnti);
    cfg.start_symbol = control.grant->symbol_start;
    cfg.dmrs_id = cfg.data_id = pci_;
    const auto decoded = phy.downlink(cfg, iq);
    if (decoded.crc)
        return false;
    if (state_ == State::have_mib) {
        if (!xsai_sib1_decode(decoded.payload.data(), decoded.payload.size(), &config_) || !valid_profile(config_))
            return false;
        state_ = State::have_sib;
    } else if (state_ == State::sent_prach) {
        const auto temporary = check_rar(decoded.payload, rapid_);
        if (!temporary || at.index() < PrachSlot.index() || at.index() - PrachSlot.index() > 20)
            return false;
        temporary_rnti_ = *temporary;
        msg3_at_ = add_slots(at, config_.msg3_k2 + Msg3Delta);
        state_ = State::have_rar;
    } else {
        if (!check_msg4(decoded.payload, identity_))
            return false;
        ack_at_ = add_slots(at, control.grant->k1);
        state_ = State::have_msg4;
    }
    return true;
}

std::optional<PrachIq> Ue::prach(SlotId at)
{
    // Configuration index 157 is FR1 TDD B4, subframe 4, one 30 kHz
    // PRACH slot per subframe (the odd slot), starting at symbol 0.
    if (state_ != State::have_sib || config_.index != 157 || at.slot != 9)
        return std::nullopt;
    rapid_ = Preamble;
    ra_rnti_ = ra_rnti(at);
    state_ = State::sent_prach;
    return short_prach(config_, rapid_);
}

std::optional<decltype(Buffers::iq)> Ue::msg3(SimulatedUe &phy, const SimulatedRu &ru, SlotId at)
{
    if (state_ != State::have_rar || at != msg3_at_ || temporary_rnti_ != TcRnti)
        return std::nullopt;
    UlPayload tb{};
    const uint8_t ue_value[]{0x46, 0x52, 0x71, 0xc3, 0x20};
    if (xsai_setup_request(ue_value, identity_.data()) != identity_.size())
        return std::nullopt;
    tb[0] = 0x34;
    std::ranges::copy(identity_, tb.begin() + 1);
    tb[7] = 0x3f;
    state_ = State::sent_msg3;
    return ru.uplink(at, phy.uplink(at, 0, tb, temporary_rnti_));
}

std::optional<decltype(Buffers::iq)> Ue::ack(const SimulatedRu &ru, SlotId at)
{
    if (state_ != State::have_msg4 || at != ack_at_)
        return std::nullopt;
    state_ = State::connected;
    return ru.uplink(at, harq::transmit(at, harq::Feedback::ack));
}
} // namespace aerial::offline::access
