/* SPDX-License-Identifier: Apache-2.0 */
#include "prach_rach.hpp"

extern "C" {
#include "nfapi_nr_interface_scf.h"
#include "nr_fapi_p7.h"
}

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

std::vector<uint8_t> pack_oai_rach_indication(uint16_t frame, uint16_t slot, uint8_t highest_mu, float ta_offset_us,
                                           std::span<const PrachRachOccasion> occasions)
{
    constexpr unsigned HeaderBytes = 5, PduBytes = 8, PreambleBytes = 7;
    constexpr float ta_base = (480000.f * 4096.f) / (16.f * 64.f) * 1e-6f;
    if (frame >= 1024 || highest_mu > 1 || slot >= (10u << highest_mu) || !std::isfinite(ta_offset_us)
        || occasions.empty() || occasions.size() > NFAPI_NR_RACH_IND_MAX_PDU)
        throw std::invalid_argument("Invalid FAPI PRACH indication geometry");

    std::vector<nfapi_nr_prach_indication_pdu_t> pdus;
    size_t bytes = HeaderBytes;
    for (unsigned i = 0; i < occasions.size(); ++i) {
        const auto &in = occasions[i];
        if (in.physical_cell_id != occasions.front().physical_cell_id || in.physical_cell_id > 1007
            || in.symbol >= 14 || in.frequency >= 8 || !std::isfinite(in.rssi_db)
            || !std::isfinite(in.gain_db) || in.preambles.size() > 64
            || in.preambles.size() != in.delay_seconds.size() || in.preambles.size() != in.power_linear.size())
            throw std::invalid_argument("Invalid PRACH occasion data for FAPI");
        if (pdus.size() + in.preambles.size() > NFAPI_NR_RACH_IND_MAX_PDU)
            throw std::invalid_argument("Too many OAI PRACH preamble PDUs");

        // The pinned OAI MAC consumes one preamble per PDU and assumes each PDU has a preamble.
        for (unsigned j = 0; j < in.preambles.size(); ++j) {
            if (in.preambles[j] >= 64 || !std::isfinite(in.delay_seconds[j]) || in.delay_seconds[j] < 0
                || !std::isfinite(in.power_linear[j]) || in.power_linear[j] <= 0)
                throw std::invalid_argument("Invalid PRACH detection data for FAPI");
            auto &pdu = pdus.emplace_back();
            pdu.phy_cell_id = in.physical_cell_id;
            pdu.symbol_index = in.symbol;
            pdu.slot_index = slot;
            pdu.freq_index = in.frequency;
            pdu.avg_rssi = std::round(std::clamp(in.rssi_db * 2 + 128, 0.f, 254.f));
            pdu.avg_snr = UINT8_MAX;
            pdu.num_preamble = 1;
            bytes += PduBytes + PreambleBytes;
            auto &preamble = pdu.preamble_list[0];
            preamble.preamble_index = in.preambles[j];
            const float ticks = (in.delay_seconds[j] / 1e-6f - ta_offset_us) * ta_base * (1u << highest_mu);
            preamble.timing_advance = std::round(std::clamp(ticks, 0.f, 3846.f));
            const double millidecibels = 1000. * (10. * std::log10(in.power_linear[j]) + 140. - in.gain_db);
            preamble.preamble_pwr = std::round(std::clamp(millidecibels, 0., double(UINT32_MAX)));
        }
    }
    nfapi_nr_rach_indication_t indication{};
    indication.header.message_id = NFAPI_NR_PHY_MSG_TYPE_RACH_INDICATION;
    indication.sfn = frame;
    indication.slot = slot;
    indication.number_of_pdus = pdus.size();
    indication.pdu_list = pdus.data();
    std::vector<uint8_t> wire(bytes);
    auto *write = wire.data();
    if (!pack_nr_rach_indication(&indication, &write, wire.data() + wire.size(), nullptr) || write != wire.data() + wire.size())
        throw std::runtime_error("OAI RACH.indication pack failed");
    return wire;
}
