/* SPDX-License-Identifier: Apache-2.0 */
#pragma once

#include "../../phy_test.h"

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <span>

namespace aerial::offline {

enum class IqDirection : unsigned { uplink, downlink };

// Uncompressed 16-bit IQ subset with one section per eCPRI packet, 30 kHz SCS,
// and one eAxC per antenna. The simulation delivers packets in order.
class FronthaulIq {
public:
    uint64_t packets(IqDirection direction) const { return counts_[unsigned(direction)]; }

    std::vector<IQ> transfer(IqDirection direction, unsigned frame, unsigned slot, unsigned antenna,
                             unsigned first_symbol, unsigned symbols, unsigned first_rb,
                             std::span<const IQ> grid)
    {
        if (frame >= 1024 || slot >= 20 || antenna >= Antennas || first_symbol >= 14
            || !symbols || symbols > 14 - first_symbol || grid.empty() || grid.size() % (12 * symbols))
            throw std::invalid_argument("Invalid simulated fronthaul IQ grid geometry");
        const unsigned tones = grid.size() / symbols;
        if (first_rb >= 275 || tones / 12 > 275 - first_rb)
            throw std::invalid_argument("Invalid simulated fronthaul PRB range");
        const unsigned flow = unsigned(direction);
        auto &sequence = sequences_[flow][antenna];
        std::vector<IQ> received(grid.size());
        std::array<uint8_t, HeaderBytes + 48 * SectionRb> wire{};
        for (unsigned sym = 0; sym < symbols; ++sym) {
            for (unsigned offset = 0, section = 0; offset < tones; offset += 12 * SectionRb, ++section) {
                const auto count = std::min(tones - offset, 12 * SectionRb);
                const size_t start = sym * tones + offset;
                const unsigned rb = first_rb + offset / 12;
                const unsigned time = (slot / 2 << 12) | (slot % 2 << 6) | (first_symbol + sym);
                const uint32_t allocation = (section << 20) | (rb << 8) | (count / 12);
                const uint8_t radio = direction == IqDirection::downlink ? 0x90 : 0x10;
                encode(std::span(wire).first(HeaderBytes + 4 * count), radio, frame, antenna,
                       time, allocation, sequence, grid.subspan(start, count));
                // Model the packet hand-off in the guest. No original IQ is passed to the decoder.
                decode(std::span(wire).first(HeaderBytes + 4 * count), radio, frame, antenna,
                       time, allocation, sequence, std::span(received).subspan(start, count));
                ++sequence;
                ++counts_[flow];
            }
        }
        return received;
    }

private:
    static constexpr unsigned SectionRb = 24, HeaderBytes = 16, Antennas = 8;
    // Unit Q15 on the wire with 6 dB headroom in the simulated baseband.
    static constexpr float ToQ15 = 16384.f;
    std::array<std::array<uint8_t, Antennas>, 2> sequences_{};
    std::array<uint64_t, 2> counts_{};

    static void put16(uint8_t *dst, unsigned value)
    {
        dst[0] = uint8_t(value >> 8);
        dst[1] = uint8_t(value);
    }

    static unsigned get16(const uint8_t *src) { return (unsigned(src[0]) << 8) | src[1]; }

    static unsigned quantize(float value)
    {
        if (!std::isfinite(value))
            throw std::invalid_argument("Non-finite simulated fronthaul IQ");
        return uint16_t(int(std::nearbyint(std::clamp(value * ToQ15, -32768.f, 32767.f))));
    }

    static float restore(const uint8_t *src)
    {
        const unsigned raw = get16(src);
        return (int(raw) - ((raw & 0x8000u) ? 65536 : 0)) / ToQ15;
    }

    static void encode(std::span<uint8_t> wire, unsigned radio, unsigned frame, unsigned antenna,
                       unsigned time, uint32_t allocation, unsigned seq, std::span<const IQ> iq)
    {
        wire[0] = 0x10; // eCPRI version and message type 0 (IQ Data)
        wire[1] = 0;
        put16(&wire[2], wire.size() - 4);
        put16(&wire[4], antenna);
        wire[6] = uint8_t(seq);
        wire[7] = 0x80;
        wire[8] = uint8_t(radio);
        wire[9] = uint8_t(frame);
        put16(&wire[10], time);
        put16(&wire[12], allocation >> 16);
        put16(&wire[14], allocation);
        for (unsigned i = 0; i < iq.size(); ++i) {
            put16(&wire[HeaderBytes + 4 * i], quantize(iq[i].r));
            put16(&wire[HeaderBytes + 4 * i + 2], quantize(iq[i].i));
        }
    }

    static void decode(std::span<const uint8_t> wire, unsigned radio, unsigned frame, unsigned antenna,
                       unsigned time, uint32_t allocation, unsigned seq, std::span<IQ> iq)
    {
        if (wire.size() != HeaderBytes + 4 * iq.size() || wire[0] != 0x10 || wire[1]
            || get16(&wire[2]) != wire.size() - 4 || get16(&wire[4]) != antenna
            || wire[6] != seq || wire[7] != 0x80 || wire[8] != radio || wire[9] != uint8_t(frame)
            || get16(&wire[10]) != time || get16(&wire[12]) != allocation >> 16
            || get16(&wire[14]) != (allocation & 0xffff))
            throw std::runtime_error("Invalid simulated fronthaul U-plane section");
        for (unsigned i = 0; i < iq.size(); ++i)
            iq[i] = {restore(&wire[HeaderBytes + 4 * i]), restore(&wire[HeaderBytes + 4 * i + 2])};
    }
};
} // namespace aerial::offline
