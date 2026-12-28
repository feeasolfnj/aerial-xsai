/* SPDX-License-Identifier: Apache-2.0 */
#include <cuphy_api.h>
#include "pucch_f4.hpp"

#include <array>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#ifdef AERIAL_XSAI_OAI_UCI_CHECK
#include "../oai-fapi/pucch_uci.hpp"
#endif

namespace {
constexpr unsigned Subcarriers = 24 * 12;

template<class T>
void read(std::ifstream &input, T &v)
{
    if (!input.read(reinterpret_cast<char *>(&v), sizeof(v)))
        throw std::runtime_error("Truncated PUCCH F2/F3/F4 fixture");
}

void check(cuphyStatus_t status, const char *operation)
{
    if (status != CUPHY_STATUS_SUCCESS)
        throw std::runtime_error(std::string(operation) + " status=" + std::to_string(status));
}

struct Handles {
    cuphyPucchRxHndl_t rx{};
    cuphyTensorDescriptor_t iq{};
    ~Handles()
    {
        if (rx)
            cuphyDestroyPucchRx(rx);
        if (iq)
            cuphyDestroyTensorDescriptor(iq);
    }
};

struct Expected {
    unsigned status;
    std::vector<uint8_t> bits;
};

void compare(std::span<const uint8_t> buffer, unsigned byte, std::span<const uint8_t> bits)
{
    const unsigned words = (bits.size() + 31) / 32;
    if (byte % 4 || byte + words * 4 > buffer.size())
        throw std::runtime_error("Invalid PUCCH output offset");
    for (unsigned k = 0; k < words * 32; ++k) {
        const auto packed = (buffer[byte + k / 8] >> (k % 8)) & 1;
        if (packed != (k < bits.size() ? bits[k] : 0))
            throw std::runtime_error("Incorrect packed PUCCH payload or padding at bit " + std::to_string(k));
    }
}

unsigned slot_test(std::ifstream &source, const Handles &handles, unsigned test)
{
    std::array<unsigned, 3> header;
    read(source, header);
    auto [slot, hop, count] = header;
    if (!count || count > 3)
        throw std::runtime_error("Invalid long UCI request count");
    cuphyPucchCellDynPrm_t cell{};
    cell.slotNum = slot;
    cell.pucchHoppingId = hop;
    cuphyPucchCellGrpDynPrm_t group{};
    group.nCells = 1;
    group.pCellPrms = &cell;
    std::array<cuphyPucchUciPrm_t, 3> uci{};
    std::array<Expected, 3> expected{};
    for (unsigned i = 0; i < count; ++i) {
        std::array<unsigned, 12> c;
        read(source, c);
        if (c[0] < 2 || c[0] > 4)
            throw std::runtime_error("Invalid long UCI format");
        auto &p = uci[c[0] - 2];
        p.formatType = c[0];
        p.prbSize = c[1];
        p.nSym = c[2];
        p.startSym = c[3];
        p.bwpStart = 1;
        p.startPrb = c[4] - p.bwpStart;
        p.freqHopFlag = c[5] != 0;
        p.secondHopPrb = p.freqHopFlag ? c[5] - p.bwpStart : 0;
        p.AddDmrsFlag = c[6];
        p.pi2Bpsk = c[7] == 1;
        p.bitLenHarq = c[8];
        p.bitLenSr = c[9];
        p.bitLenCsiPart1 = c[10];
        p.rnti = 1234;
        p.dataScramblingId = 77;
        p.DmrsScramblingId = 41;
        p.nUplinkStreams = 2;
        p.DTXthreshold = CUPHY_DEFAULT_EXT_DTX_THRESHOLD;
        if (p.formatType == 4) {
            std::array<unsigned, 2> occ;
            read(source, occ);
            if (aerialXsaiSetPucchF4Occ(handles.rx, 2, 2) != CUPHY_STATUS_INVALID_ARGUMENT)
                throw std::runtime_error("PUCCH accepted invalid F4 OCC index");
            check(aerialXsaiSetPucchF4Occ(handles.rx, occ[0], occ[1]), "Set F4 OCC");
        }
        auto &e = expected[c[0] - 2];
        e.status = c[11];
        e.bits.resize(unsigned(p.bitLenHarq) + p.bitLenSr + p.bitLenCsiPart1);
        if (!source.read(reinterpret_cast<char *>(e.bits.data()), e.bits.size()))
            throw std::runtime_error("Truncated UCI answer");
        if (c[0] == 2) {
            group.nF2Ucis = 1;
            group.pF2UciPrms = &p;
        } else if (c[0] == 3) {
            group.nF3Ucis = 1;
            group.pF3UciPrms = &p;
        } else {
            group.nF4Ucis = 1;
            group.pF4UciPrms = &p;
        }
    }
    std::array<uint16_t, 2 * 14 * Subcarriers * 2> grid;
    read(source, grid);
    cuphyTensorPrm_t tensor{handles.iq, grid.data()};
    cuphyPucchDataIn_t input_data{&tensor};
    std::array<cuphyPucchF234OutOffsets_t, 3> offsets{};
    std::array<uint8_t, 1024> payload;
    std::array<uint8_t, 3> crc{66, 66, 66}, harq{}, csi{};
    std::array<float, 3> rssi{}, sinr{}, noise{}, rsrp{}, ta{};
    payload.fill(0xff);
    cuphyPucchDataOut_t out{};
    out.pPucchF2OutOffsets = &offsets[0];
    out.pPucchF3OutOffsets = &offsets[1];
    out.pPucchF4OutOffsets = &offsets[2];
    out.pUciPayloads = payload.data();
    out.pCrcFlags = crc.data();
    out.HarqDetectionStatus = harq.data();
    out.CsiP1DetectionStatus = csi.data();
    out.pRssi = rssi.data();
    out.pSinr = sinr.data();
    out.pInterf = noise.data();
    out.pRsrp = rsrp.data();
    out.pTaEst = ta.data();
    cuphyPucchDynPrms_t params{};
    params.procModeBmsk = PUCCH_PROC_MODE_FULL_SLOT;
    params.pCellGrpDynPrm = &group;
    params.pDataIn = &input_data;
    params.pDataOut = &out;
    params.cpuCopyOn = 1;

    if (test == 0) {
        uci[0].nBitsCsi2 = 1;
        if (cuphySetupPucchRx(handles.rx, &params, nullptr) != CUPHY_STATUS_UNSUPPORTED_CONFIG)
            throw std::runtime_error("PUCCH accepted unsupported CSI Part 2");
        uci[0].nBitsCsi2 = 0;
        uci[0].uciP1P2Crpd_t.numPart2s = 1;
        if (cuphySetupPucchRx(handles.rx, &params, nullptr) != CUPHY_STATUS_UNSUPPORTED_CONFIG)
            throw std::runtime_error("PUCCH accepted unsupported dynamic CSI Part 2");
        uci[0].uciP1P2Crpd_t.numPart2s = 0;
    }
    check(cuphySetupPucchRx(handles.rx, &params, nullptr), "F2/F3/F4 SetupPucchRx");
    check(cuphyRunPucchRx(handles.rx, PUCCH_PROC_MODE_FULL_SLOT), "F2/F3/F4 RunPucchRx");
    unsigned index = 0, crc_index = 0, previous_end = 0;
    for (unsigned i = 0; i < uci.size(); ++i) {
        const auto &u = uci[i];
        const auto &e = expected[i];
        if (e.bits.empty())
            continue;
        const auto &o = offsets[i];
        const auto bits = std::span<const uint8_t>(e.bits);
        if (o.HarqDetectionStatusOffset != index || o.CsiP1DetectionStatusOffset != index
            || o.uciSeg1PayloadByteOffset != previous_end || harq[index] != e.status || csi[index] != e.status)
            throw std::runtime_error("Slot " + std::to_string(slot) + " format " + std::to_string(u.formatType)
                                     + " detection status=" + std::to_string(harq[index]) + " expected=" + std::to_string(e.status));
        unsigned next = previous_end;
        auto check_part = [&](unsigned offset, std::span<const uint8_t> part) {
            if (offset != next)
                throw std::runtime_error("PUCCH output regions overlap or have unexpected alignment");
            compare(payload, offset, part);
            next += 4 * ((part.size() + 31) / 32);
        };
        check_part(o.uciSeg1PayloadByteOffset, bits);
        if (u.bitLenHarq)
            check_part(o.harqPayloadByteOffset, bits.first(u.bitLenHarq));
        if (u.bitLenSr)
            check_part(o.srPayloadByteOffset, bits.subspan(u.bitLenHarq, u.bitLenSr));
        if (u.bitLenCsiPart1)
            check_part(o.csi1PayloadByteOffset, bits.last(u.bitLenCsiPart1));
        previous_end = next;
        if (bits.size() > 11 && (o.uciSeg1CrcFlagOffset != crc_index || crc[crc_index++] != (e.status != 1)))
            throw std::runtime_error("Incorrect PUCCH CRC flag");
        if (e.status != 3 && (!std::isfinite(rssi[index]) || !std::isfinite(sinr[index])))
            throw std::runtime_error("Non-finite PUCCH metric for detected UCI");
        if (e.status == 3 && ta[index] != 0)
            throw std::runtime_error("Invalid timing reported for PUCCH DTX");
        std::printf("XSAI_CUPHY_PUCCH_LONG slot=%u format=%u bits=%zu status=%u payload_errors=0\n",
                    slot, unsigned(u.formatType), bits.size(), unsigned(harq[index]));
        ++index;
    }
    if (previous_end < payload.size() && payload[previous_end] != 0xff)
        throw std::runtime_error("PUCCH wrote past the last output section");
#ifdef AERIAL_XSAI_OAI_UCI_CHECK
    check_oai_pucch_uci(slot, group, out, std::span(payload).first(previous_end));
#endif
    return index;
}
} // namespace

void check_long_pucch(const char *path)
{
    std::ifstream source(path, std::ios::binary);
    std::array<char, 8> magic;
    read(source, magic);
    if (std::string(magic.data(), magic.size()) != "XSAIPUC2")
        throw std::runtime_error("Invalid PUCCH F2/F3/F4 fixture header");
    unsigned count, total = 0;
    read(source, count);
    if (!count || count > 100)
        throw std::runtime_error("Bad PUCCH F2/F3/F4 case count");
    Handles handles;
    check(cuphyCreateTensorDescriptor(&handles.iq), "CreateTensorDescriptor for F2/F3/F4");
    const int dims[]{Subcarriers, 14, 2};
    check(cuphySetTensorDescriptor(handles.iq, CUPHY_C_16F, 3, dims, nullptr, 0), "SetTensorDescriptor for F2/F3/F4");
    cuphyCellStatPrm_t cell{};
    cell.nPrbUlBwp = 24;
    cell.nRxAnt = 2;
    cell.mu = 1;
    cuphyPucchStatPrms_t config{};
    config.nMaxCells = config.nMaxCellsPerSlot = 1;
    config.pCellStatPrms = &cell;
    config.polarDcdrListSz = 1;
    config.uciOutputMode = 1;
    check(cuphyCreatePucchRx(&handles.rx, &config, nullptr), "CreatePucchRx for F2/F3/F4");
    for (unsigned test = 0; test < count; ++test)
        total += slot_test(source, handles, test);
    if (source.peek() != EOF)
        throw std::runtime_error("Trailing PUCCH F2/F3/F4 fixture data");
    std::printf("XSAI_CUPHY_PUCCH_LONG_PASS handle=1 slots=%u uci=%u\n", count, total);
}
