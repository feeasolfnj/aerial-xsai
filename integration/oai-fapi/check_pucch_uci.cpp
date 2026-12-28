/* SPDX-License-Identifier: Apache-2.0 */
#include "pucch_uci.hpp"

extern "C" {
#include "nfapi_nr_interface_scf.h"
#include "nr_fapi_p7.h"
}

#include <array>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>

namespace {
struct Decoded {
    nfapi_nr_uci_indication_t indication{};
    ~Decoded()
    {
        if (!indication.uci_list)
            return;
        for (unsigned i = 0; i < indication.num_ucis; ++i) {
            const auto &pdu = indication.uci_list[i];
            if (pdu.pdu_type != NFAPI_NR_UCI_FORMAT_2_3_4_PDU_TYPE)
                continue;
            const auto &p = pdu.pucch_pdu_format_2_3_4;
            std::free(p.sr.sr_payload);
            std::free(p.harq.harq_payload);
            std::free(p.csi_part1.csi_part1_payload);
        }
        std::free(indication.uci_list);
    }
};

void compare_part(const uint8_t *decoded, unsigned offset, unsigned bits,
                  std::span<const uint8_t> original, bool valid)
{
    if (!bits)
        return;
    for (unsigned j = 0; j < 8 * (bits / 8 + 1); ++j) {
        const unsigned expected = (valid && j < bits) ? (original[offset + j / 8] >> (j % 8)) & 1u : 0u;
        if (((decoded[j / 8] >> (j % 8)) & 1u) != expected)
            throw std::runtime_error("OAI FAPI UCI payload or pad bit mismatch");
    }
}
} // namespace

void check_oai_pucch_uci(uint16_t slot, const cuphyPucchCellGrpDynPrm_t &group,
                         const cuphyPucchDataOut_t &output, std::span<const uint8_t> payload)
{
    const std::array<uint32_t, 3> handles{42, 43, 44};
    const unsigned count = group.nF2Ucis + group.nF3Ucis + group.nF4Ucis;
    auto wire = pack_oai_pucch_uci(9, slot, group, std::span(handles).first(count), output, payload);
    auto *position = wire.data();
    Decoded decoded;
    auto &msg = decoded.indication;
    if (!unpack_nr_uci_indication(&position, wire.data() + wire.size(), &msg, nullptr)
        || position != wire.data() + wire.size() || msg.sfn != 9 || msg.slot != slot || msg.num_ucis != count)
        throw std::runtime_error("OAI P7 UCI.indication decode failed");
    for (unsigned i = 0; i < count; ++i) {
        const bool format2 = i < group.nF2Ucis;
        const bool format3 = i < group.nF2Ucis + group.nF3Ucis;
        const auto &src = format2 ? *group.pF2UciPrms : format3 ? *group.pF3UciPrms : *group.pF4UciPrms;
        const auto &offset = format2 ? *output.pPucchF2OutOffsets
            : format3 ? *output.pPucchF3OutOffsets : *output.pPucchF4OutOffsets;
        const auto &pdu = msg.uci_list[i];
        const auto &p = pdu.pucch_pdu_format_2_3_4;
        const auto harq_status = output.HarqDetectionStatus[i];
        const auto csi_status = output.CsiP1DetectionStatus[i];
        constexpr uint8_t crc_values[] = {255, 0, 1, 1, 2};
        const unsigned bitmap = (src.bitLenSr ? 1u : 0u) | (src.bitLenHarq ? 2u : 0u) | (src.bitLenCsiPart1 ? 4u : 0u);
        if (pdu.pdu_type != NFAPI_NR_UCI_FORMAT_2_3_4_PDU_TYPE || p.handle != handles[i]
            || p.rnti != src.rnti || p.pucch_format != src.formatType - 2 || p.pduBitmap != bitmap
            || p.sr.sr_bit_len != src.bitLenSr || p.harq.harq_bit_len != src.bitLenHarq || p.csi_part1.csi_part1_bit_len != src.bitLenCsiPart1
            || (src.bitLenHarq && p.harq.harq_crc != crc_values[harq_status])
            || (src.bitLenCsiPart1 && p.csi_part1.csi_part1_crc != crc_values[csi_status]))
            throw std::runtime_error("OAI FAPI UCI layout, metadata or CRC mismatch");
        compare_part(p.sr.sr_payload, offset.srPayloadByteOffset, src.bitLenSr, payload, harq_status == 1 || harq_status == 4);
        compare_part(p.harq.harq_payload, offset.harqPayloadByteOffset, src.bitLenHarq, payload, harq_status == 1 || harq_status == 4);
        compare_part(p.csi_part1.csi_part1_payload, offset.csi1PayloadByteOffset, src.bitLenCsiPart1, payload, csi_status == 1 || csi_status == 4);
    }
    if (const char *directory = std::getenv("XSAI_OAI_UCI_WIRE")) {
        const auto path = std::filesystem::path(directory) / ("slot-" + std::to_string(slot) + ".p7");
        std::ofstream file(path, std::ios::binary);
        if (!file.write(reinterpret_cast<const char *>(wire.data()), wire.size()))
            throw std::runtime_error("Cannot save OAI UCI indication body");
    }
    std::printf("XSAI_OAI_PUCCH_UCI_PASS sfn=9 slot=%u uci=%u bytes=%zu\n", slot, count, wire.size());
}
