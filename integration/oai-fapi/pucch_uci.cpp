/* SPDX-License-Identifier: Apache-2.0 */
#include "pucch_uci.hpp"

extern "C" {
#include "nfapi_nr_interface_scf.h"
#include "nr_fapi_p7.h"
}

#include <algorithm>
#include <array>
#include <cstdlib>
#include <stdexcept>

namespace {
constexpr unsigned MaxBytes = 1706 / 8 + 1;

unsigned copy_part(std::span<uint8_t> destination, std::span<const uint8_t> source,
                   unsigned offset, unsigned bits, bool valid)
{
    // This OAI P7 codec sends floor(bits/8)+1 bytes, even for exact multiples of eight.
    // The extra byte comes from zero-initialised storage, never from the next cuPHY field.
    const unsigned bytes = (bits + 7) / 8;
    if (bits / 8 + 1 > destination.size() || offset > source.size() || bytes > source.size() - offset)
        throw std::invalid_argument("Invalid cuPHY UCI payload range");
    if (valid)
        std::copy_n(source.data() + offset, bytes, destination.data());
    if (bits % 8)
        destination[bytes - 1] &= (1u << (bits % 8)) - 1;
    return bits / 8 + 1;
}

uint8_t legacy_crc(unsigned status)
{
    switch (status) {
        case 1: return 0; // CRC pass
        case 2: return 1; // CRC failure
        case 3: return 1; // DTX. The legacy MAC must not interpret payload as valid.
        case 4: return 2; // Detected short UCI without CRC
        default: throw std::invalid_argument("Invalid cuPHY UCI detection status");
    }
}

using Parts = std::array<std::array<uint8_t, MaxBytes>, 3>;

void set_pdu(nfapi_nr_uci_t &pdu, Parts &storage, uint32_t handle, const cuphyPucchUciPrm_t &u,
             const cuphyPucchF234OutOffsets_t &offset, const cuphyPucchDataOut_t &out,
             std::span<const uint8_t> payload, unsigned metric)
{
    if (u.nBitsCsi2 || u.uciP1P2Crpd_t.numPart2s || u.bitLenSr > 4
        || unsigned(u.bitLenHarq) + u.bitLenSr + u.bitLenCsiPart1 > 1706
        || offset.HarqDetectionStatusOffset != metric || offset.CsiP1DetectionStatusOffset != metric)
        throw std::invalid_argument("Unsupported UCI indication geometry");

    pdu.pdu_type = NFAPI_NR_UCI_FORMAT_2_3_4_PDU_TYPE;
    auto &body = pdu.pucch_pdu_format_2_3_4;
    body.handle = handle;
    body.rnti = u.rnti;
    body.pucch_format = u.formatType - 2;
    body.ul_cqi = 0xff;
    body.timing_advance = 0xffff;
    body.rssi = 0xffff;
    unsigned bytes = 13; // Fixed body fields, excluding the common type/size pair.
    if (u.bitLenSr) {
        const auto status = out.HarqDetectionStatus[metric];
        body.pduBitmap |= 1;
        body.sr = {u.bitLenSr, storage[0].data()};
        bytes += 2 + copy_part(storage[0], payload, offset.srPayloadByteOffset, u.bitLenSr, status == 1 || status == 4);
    }
    if (u.bitLenHarq) {
        const auto status = out.HarqDetectionStatus[metric];
        body.pduBitmap |= 2;
        body.harq = {legacy_crc(status), u.bitLenHarq, storage[1].data()};
        bytes += 3 + copy_part(storage[1], payload, offset.harqPayloadByteOffset, u.bitLenHarq, status == 1 || status == 4);
    }
    if (u.bitLenCsiPart1) {
        const auto status = out.CsiP1DetectionStatus[metric];
        body.pduBitmap |= 4;
        body.csi_part1 = {legacy_crc(status), u.bitLenCsiPart1, storage[2].data()};
        bytes += 3 + copy_part(storage[2], payload, offset.csi1PayloadByteOffset, u.bitLenCsiPart1, status == 1 || status == 4);
    }
    if (!body.pduBitmap)
        throw std::invalid_argument("Empty PUCCH UCI indication");
    pdu.pdu_size = bytes + 4;
}
} // namespace

std::vector<uint8_t> pack_oai_pucch_uci(uint16_t sfn, uint16_t slot,
                                      const cuphyPucchCellGrpDynPrm_t &group,
                                      std::span<const uint32_t> handles,
                                      const cuphyPucchDataOut_t &output,
                                      std::span<const uint8_t> payload)
{
    const unsigned count = group.nF2Ucis + group.nF3Ucis + group.nF4Ucis;
    if (sfn >= 1024 || slot >= 20 || group.nCells != 1 || group.nF0Ucis || group.nF1Ucis
        || !count || group.nF2Ucis > 1 || group.nF3Ucis > 1 || group.nF4Ucis > 1 || handles.size() != count
        || !output.HarqDetectionStatus || !output.CsiP1DetectionStatus
        || (group.nF2Ucis && (!group.pF2UciPrms || !output.pPucchF2OutOffsets || group.pF2UciPrms->formatType != 2))
        || (group.nF3Ucis && (!group.pF3UciPrms || !output.pPucchF3OutOffsets || group.pF3UciPrms->formatType != 3))
        || (group.nF4Ucis && (!group.pF4UciPrms || !output.pPucchF4OutOffsets || group.pF4UciPrms->formatType != 4)))
        throw std::invalid_argument("Unsupported PUCCH FAPI request");

    std::array<nfapi_nr_uci_t, 3> pdus{};
    std::array<Parts, 3> storage{};
    if (group.nF2Ucis)
        set_pdu(pdus[0], storage[0], handles[0], *group.pF2UciPrms, *output.pPucchF2OutOffsets, output, payload, 0);
    if (group.nF3Ucis) {
        const unsigned i = group.nF2Ucis;
        set_pdu(pdus[i], storage[i], handles[i], *group.pF3UciPrms, *output.pPucchF3OutOffsets, output, payload, i);
    }
    if (group.nF4Ucis) {
        const unsigned i = group.nF2Ucis + group.nF3Ucis;
        set_pdu(pdus[i], storage[i], handles[i], *group.pF4UciPrms, *output.pPucchF4OutOffsets, output, payload, i);
    }
    nfapi_nr_uci_indication_t indication{};
    indication.header.message_id = NFAPI_NR_PHY_MSG_TYPE_UCI_INDICATION;
    indication.sfn = sfn;
    indication.slot = slot;
    indication.num_ucis = count;
    indication.uci_list = pdus.data();
    std::vector<uint8_t> wire(6 + pdus[0].pdu_size + pdus[1].pdu_size + pdus[2].pdu_size);
    auto *position = wire.data();
    if (!pack_nr_uci_indication(&indication, &position, wire.data() + wire.size(), nullptr) || position != wire.data() + wire.size())
        throw std::runtime_error("OAI P7 UCI.indication encode failed");
    return wire;
}
