/* SPDX-License-Identifier: Apache-2.0 */
#pragma once

#include "link.hpp"

#include <optional>

namespace aerial::offline::dci {
inline constexpr unsigned PayloadBits = 41, Aggregation = 4, ScramblingId = 41;
inline constexpr unsigned DlCce = 0, UlCce = 4;
inline constexpr unsigned DlStart = 1, DlDmrs = (1u << 2) | (1u << 7) | (1u << 11);
using WireBits = std::array<uint8_t, (PayloadBits + 7) / 8>;

struct Pdu {
    WireBits payload;
    uint16_t crc_rnti;
    unsigned cce;
};

struct Grant {
    bool downlink;
    unsigned rb_start, rb_count, symbol_start, symbols, mcs, harq, rv, ndi, k, k1;
};

enum class Status : uint32_t { absent, crc_failed, unsupported, decoded };
enum class Search { ue, system_information, random_access };

struct Reception {
    Status status;
    std::optional<Grant> grant;
};

Pdu downlink(unsigned harq, uint16_t crc_rnti, unsigned rv = 0, unsigned ndi = 1, unsigned k1 = 5);
Pdu common_downlink(uint16_t rnti, Search search);
Pdu uplink(unsigned tdra, const UlGrant &grant, uint16_t crc_rnti);
std::optional<Grant> parse(const WireBits &payload);
void transmit(SlotId at, const Pdu &pdu, uint16_t scrambling_rnti, std::span<uint32_t> grid);
Reception receive(SlotId at, unsigned cce, uint16_t rnti, std::span<const IQ> grid, Search search = Search::ue);

std::vector<uint8_t> encode_dl_polar(std::span<const uint8_t> bits, std::span<const uint32_t> place,
                                     std::span<const uint32_t> mapping, std::optional<uint16_t> dci_rnti);
std::optional<std::vector<uint8_t>> decode_dl_polar(std::span<const float> llr,
    std::span<const uint32_t> place, std::span<const uint32_t> mapping, unsigned payload, std::optional<uint16_t> dci_rnti);
} // namespace aerial::offline::dci
