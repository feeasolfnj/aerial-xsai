/* SPDX-License-Identifier: Apache-2.0 */
#include "prach_rach.hpp"

extern "C" {
#include "nfapi_nr_interface_scf.h"
#include "nr_fapi_p7.h"
}

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>

static size_t check_packet(unsigned batch, std::span<const PrachRachOccasion> occasions)
{
    const unsigned slot = 5 + batch;
    auto packet = pack_oai_rach_indication(9, slot, 1, 0, occasions);
    auto *read = packet.data();
    nfapi_nr_rach_indication_t decoded{};
    const bool ok = unpack_nr_rach_indication(&read, packet.data() + packet.size(), &decoded, nullptr);
    const std::unique_ptr<nfapi_nr_prach_indication_pdu_t, decltype(&std::free)> cleanup(decoded.pdu_list, &std::free);
    size_t num_preambles = 0;
    for (const auto &src : occasions)
        num_preambles += src.preambles.size();
    if (!ok || read != packet.data() + packet.size() || decoded.sfn != 9 || decoded.slot != slot
        || decoded.number_of_pdus != num_preambles)
        throw std::runtime_error("OAI RACH.indication header or length mismatch");
    unsigned count = 0;
    for (const auto &src : occasions) {
        const long rssi = std::clamp(std::lround(src.rssi_db / .5f) + 128, 0l, 254l);
        for (unsigned k = 0; k < src.preambles.size(); ++k) {
            const auto &pdu = decoded.pdu_list[count];
            if (pdu.phy_cell_id != src.physical_cell_id || pdu.freq_index != src.frequency
                || pdu.symbol_index != src.symbol || pdu.slot_index != slot || pdu.num_preamble != 1
                || pdu.avg_rssi != rssi || pdu.avg_snr != UINT8_MAX)
                throw std::runtime_error("OAI RACH.indication occasion mismatch");
            const auto &entry = pdu.preamble_list[0];
            const double tick = src.delay_seconds[k] / (16. * 64. / (480000. * 4096.) / 2.);
            const auto power = std::lround(140000. - 1000. * src.gain_db + 10000. * std::log10(src.power_linear[k]));
            // At exactly half of a TA tick the source float can round to either neighbor.
            const bool ta_valid = std::abs(tick - entry.timing_advance) <= .50001;
            if (entry.preamble_index != src.preambles[k] || !ta_valid || entry.preamble_pwr != power)
                throw std::runtime_error("OAI RACH.indication preamble, TA or power mismatch");
            ++count;
        }
    }
    if (const char *directory = std::getenv("XSAI_OAI_RACH_WIRE")) {
        const auto path = std::filesystem::path(directory) / ("batch-" + std::to_string(batch) + "-cell-"
                          + std::to_string(occasions.front().physical_cell_id) + ".p7");
        std::ofstream file(path, std::ios::binary);
        if (!file.write(reinterpret_cast<const char *>(packet.data()), packet.size()))
            throw std::runtime_error("Cannot save OAI RACH.indication");
    }
    return packet.size();
}

void check_oai_rach_indication(unsigned batch, std::span<const PrachRachOccasion> occasions)
{
    size_t count = 0, bytes = 0;
    for (const auto &src : occasions) {
        count += src.preambles.size();
        bytes += check_packet(batch, std::span(&src, 1));
    }
    if (occasions.size() > 1) {
        bool mixed_cell_rejected = false;
        try {
            pack_oai_rach_indication(9, 5 + batch, 1, 0, occasions);
        } catch (const std::invalid_argument &) {
            mixed_cell_rejected = true;
        }
        if (!mixed_cell_rejected)
            throw std::runtime_error("Mixed-cell RACH indication was accepted");
    }
    std::printf("XSAI_OAI_PRACH_RACH_PASS batch=%u occasions=%zu preambles=%zu bytes=%zu\n",
                batch, occasions.size(), count, bytes);
}
