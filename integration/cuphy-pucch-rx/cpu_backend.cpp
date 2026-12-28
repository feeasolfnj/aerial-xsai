/* SPDX-License-Identifier: Apache-2.0 */
#include <cuphy_api.h>

#include "../cuphy-cpu/tensor.hpp"
#include "long_uci.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>

namespace {
namespace fs = std::filesystem;
constexpr unsigned Tones = 12, SlotSymbols = 14, MaxRx = 4;
constexpr unsigned SubcarrierSpacing = 30000, SlotsPerFrame = 20;

template<class T, size_t Size>
void read_table(const fs::path &path, std::array<T, Size> &values, size_t count = Size)
{
    std::ifstream file(path, std::ios::binary);
    if (!file.read(reinterpret_cast<char *>(values.data()), count * sizeof(T)) || file.peek() != EOF)
        throw std::runtime_error("Invalid PUCCH coefficient table: " + path.string());
}

struct Tables {
    std::array<IQ, 30 * Tones> base0, base1;
    std::array<IQ, Tones * Tones> phase0, phase1;
    std::array<IQ, Tones> shift;
    std::array<float, Tones * Tones> frequency;
    std::array<float, 8 * Tones> noise;
    std::array<std::array<IQ, 49>, 8> occ;
    std::array<std::array<float, 49>, 11> time;

    explicit Tables(const fs::path &directory)
    {
        read_table(directory / "pucch0_base.bin", base0);
        read_table(directory / "pucch0_phase.bin", phase0);
        read_table(directory / "f1_rBase.bin", base1);
        read_table(directory / "f1_csPhaseRamp.bin", phase1);
        read_table(directory / "f1_s.bin", shift);
        read_table(directory / "f1_Wf.bin", frequency);
        read_table(directory / "f1_W_noiseIso.bin", noise);
        for (unsigned n = 2; n <= 7; ++n)
            read_table(directory / ("f1_tOCC_" + std::to_string(n) + ".bin"), occ[n], n * n);
        constexpr const char *names[]{"Wt1_2_2", "Wt_3_2", "Wt1_3_3", "Wt_4_3", "Wt_4_4", "Wt_5_4",
                                      "Wt_5_5", "Wt_6_5", "Wt_6_6", "Wt_7_6", "Wt_7_7"};
        for (unsigned n = 4; n <= 14; ++n)
            read_table(directory / (std::string("f1_") + names[n - 4] + ".bin"), time[n - 4], n / 2 * ((n + 1) / 2));
    }
};

} // namespace

std::array<unsigned, 14> pucch_gold_bytes(unsigned seed, unsigned skip, unsigned count)
{
    uint32_t x1 = 1, x2 = seed;
    auto next = [&] {
        const unsigned bit = (x1 ^ x2) & 1u;
        x1 = (x1 >> 1) | (((x1 ^ (x1 >> 3)) & 1u) << 30);
        x2 = (x2 >> 1) | (((x2 ^ (x2 >> 1) ^ (x2 >> 2) ^ (x2 >> 3)) & 1u) << 30);
        return bit;
    };
    for (unsigned i = 0; i < 1600 + skip; ++i)
        next();
    std::array<unsigned, SlotSymbols> sequence{};
    for (unsigned j = 0; j < count; ++j)
        for (unsigned bit = 0; bit < 8; ++bit)
            sequence[j] |= next() << bit;
    return sequence;
}

namespace {
float unpack_half(uint16_t bits)
{
    const uint32_t sign = uint32_t(bits & 0x8000u) << 16;
    const unsigned exponent = (bits >> 10) & 31u;
    const unsigned mantissa = bits & 1023u;
    if (exponent == 31)
        return std::bit_cast<float>(sign | 0x7f800000u | (mantissa << 13));
    if (exponent)
        return std::bit_cast<float>(sign | ((exponent + 112u) << 23) | (mantissa << 13));
    const float magnitude = std::ldexp(float(mantissa), -24);
    return sign ? -magnitude : magnitude;
}

struct Request {
    cuphyPucchUciPrm_t uci{};
    std::vector<IQ> samples;
    bool scheduled = false;
};

void put_decisions(cuphyPucchF0F1UciOut_t &out, const cuphyPucchUciPrm_t &u, const unsigned *bits)
{
    out.NumHarq = u.bitLenHarq;
    out.HarqValues[0] = bits[1];
    out.HarqValues[1] = u.bitLenHarq && !bits[0] ? 2 : bits[2];
    out.SRindication = bits[3];
    out.SRconfidenceLevel = out.HarqconfidenceLevel = bits[4];
}

cuphyPucchF0F1UciOut_t decode(const Tables &t, unsigned slot, unsigned hop_id, const Request &request)
{
    const auto &u = request.uci;
    const unsigned ns = u.nSym, nr = u.nUplinkStreams;
    const auto common = pucch_gold_bytes(hop_id, 8 * (SlotSymbols * slot + u.startSym), ns);
    const float threshold = u.DTXthreshold <= CUPHY_DEFAULT_EXT_DTX_THRESHOLD ? 1.f : u.DTXthreshold;
    cuphyPucchF0F1UciOut_t out{};
    if (u.formatType == 0) {
        const auto hop = u.groupHopFlag ? pucch_gold_bytes(hop_id / 30, 16 * slot, 2) : decltype(common){};
        const auto base0 = (hop_id % 30 + hop[0]) % 30;
        const auto base1 = (hop_id % 30 + hop[u.freqHopFlag ? 1 : 0]) % 30;
        std::array<float, 24> energies;
        std::array<float, 2> power;
        std::array<unsigned, 6> bits;
        std::array<float, 4> metrics;
        pucch_stage(0, ns * Tones, {request.samples.data(), t.base0.data(), t.phase0.data(), energies.data(), power.data()},
               {ns, nr, base0, base1});
        pucch_stage(1, 1, {energies.data(), power.data(), bits.data(), metrics.data()},
               {ns, nr, u.bitLenHarq, u.srFlag, u.initialCyclicShift, common[0], common[1]}, {threshold});
        put_decisions(out, u, bits.data());
        out.RSSI = 10.f * std::log10(metrics[3]);
        out.RSRP = 10.f * std::log10(metrics[2]);
        return out;
    }

    const unsigned dmrs = (ns + 1) / 2, data = ns / 2;
    std::array<unsigned, SlotSymbols> shifts;
    std::array<IQ, SlotSymbols> occ;
    for (unsigned i = 0; i < ns; ++i) {
        const unsigned size = (i & 1) ? data : dmrs;
        occ[i] = t.occ[size][u.timeDomainOccIdx * size + i / 2];
        shifts[i] = (common[i] + u.initialCyclicShift) % Tones;
    }
    std::array<IQ, SlotSymbols * MaxRx * Tones> despread;
    std::array<IQ, SlotSymbols / 2 * MaxRx * Tones> estimate;
    std::array<unsigned, 5> bits;
    std::array<float, 8> metrics;
    const auto base = hop_id % 30;
    pucch_stage(11, ns * nr * Tones, {request.samples.data(), t.base1.data(), t.phase1.data(), t.shift.data(),
           occ.data(), shifts.data(), despread.data()}, {ns, nr, base});
    pucch_stage(12, data * nr * Tones, {despread.data(), t.frequency.data(), t.time[ns - 4].data(),
           t.shift.data(), estimate.data()}, {ns, nr, base});
    pucch_stage(13, 1, {request.samples.data(), despread.data(), estimate.data(), t.noise.data(), t.shift.data(),
           bits.data(), metrics.data()}, {ns, nr, base, u.bitLenHarq, u.srFlag}, {threshold, SubcarrierSpacing});
    put_decisions(out, u, bits.data());
    out.RSRP = 10.f * std::log10(metrics[3]);
    out.RSSI = 10.f * std::log10(metrics[4]);
    out.InterfDB = metrics[5] > 0 ? 10.f * std::log10(metrics[5]) : -99.f;
    out.SinrDB = metrics[3] > 0 && metrics[5] > 0 ? 10.f * std::log10(metrics[3] / metrics[5]) : -99.f;
    out.taEstMicroSec = metrics[6];
    return out;
}

unsigned pack(uint8_t *buffer, unsigned offset, std::span<const uint8_t> bits)
{
    const unsigned bytes = 4 * ((bits.size() + 31) / 32);
    std::fill_n(buffer + offset, bytes, uint8_t{0});
    for (unsigned k = 0; k < bits.size(); ++k)
        buffer[offset + k / 8] |= bits[k] << (k % 8);
    return offset + bytes;
}

void write_long(cuphyPucchDataOut_t &out, unsigned index, unsigned &crc_index, unsigned &byte,
                const cuphyPucchUciPrm_t &u, const PucchLongResult &r)
{
    auto &offset = u.formatType == 2 ? *out.pPucchF2OutOffsets
        : u.formatType == 3 ? *out.pPucchF3OutOffsets : *out.pPucchF4OutOffsets;
    offset = {};
    offset.HarqDetectionStatusOffset = offset.CsiP1DetectionStatusOffset = offset.CsiP2DetectionStatusOffset = index;
    offset.dtxFlagOffset = offset.dtxF2RMFlagOffset = offset.RSSIoffset = offset.snrOffset = index;
    offset.RSRPoffset = offset.InterfOffset = offset.taEstOffset = offset.numCsi2BitsOffset = index;
    offset.uciSeg1PayloadByteOffset = byte;
    byte = pack(out.pUciPayloads, byte, r.bits);
    const auto bits = std::span(r.bits);
    if (u.bitLenHarq) {
        offset.harqPayloadByteOffset = byte;
        byte = pack(out.pUciPayloads, byte, bits.first(u.bitLenHarq));
    }
    if (u.bitLenSr) {
        offset.srPayloadByteOffset = byte;
        byte = pack(out.pUciPayloads, byte, bits.subspan(u.bitLenHarq, u.bitLenSr));
    }
    if (u.bitLenCsiPart1) {
        offset.csi1PayloadByteOffset = byte;
        byte = pack(out.pUciPayloads, byte, bits.last(u.bitLenCsiPart1));
    }
    const bool polar = bits.size() > 11;
    const bool crc_pass = r.crc_ok && !r.dtx;
    const uint8_t status = r.dtx ? 3 : polar ? (crc_pass ? 1 : 2) : 4;
    if (polar) {
        offset.uciSeg1CrcFlagOffset = offset.harqCrcFlagOffset = offset.srCrcFlagOffset = offset.csi1CrcFlagOffset = crc_index;
        if (out.pCrcFlags)
            out.pCrcFlags[crc_index] = !crc_pass;
        ++crc_index;
    }
    if (out.HarqDetectionStatus)
        out.HarqDetectionStatus[index] = status;
    if (out.CsiP1DetectionStatus)
        out.CsiP1DetectionStatus[index] = status;
    if (out.pRssi)
        out.pRssi[index] = 10.f * std::log10(r.rssi);
    if (out.pSinr)
        out.pSinr[index] = 10.f * std::log10(r.signal / r.noise);
    if (out.pInterf)
        out.pInterf[index] = 10.f * std::log10(r.noise);
    if (out.pRsrp)
        out.pRsrp[index] = 10.f * std::log10(r.signal);
    if (out.pTaEst)
        out.pTaEst[index] = r.ta;
    if (out.pNumCsi2Bits)
        out.pNumCsi2Bits[index] = 0;
}
} // namespace

struct cuphyPucchRx {
    Tables tables;
    PucchLongTables long_tables;
    unsigned subcarriers = 0, antennas = 0, slot = 0, hop_id = 0;
    unsigned list_size = 8;
    std::array<Request, 5> requests;
    PucchF4Occ f4_occ;
    cuphyPucchDataOut_t output{};
    bool configured = false;

    explicit cuphyPucchRx(const fs::path &path) : tables(path), long_tables(path) {}
};

cuphyStatus_t CUPHYWINAPI cuphyCreatePucchRx(cuphyPucchRxHndl_t *handle,
                                           const cuphyPucchStatPrms_t *params, cudaStream_t stream)
{
    if (!handle)
        return CUPHY_STATUS_INVALID_ARGUMENT;
    *handle = nullptr;
    if (!params || !params->pCellStatPrms)
        return CUPHY_STATUS_INVALID_ARGUMENT;
    const auto &cell = *params->pCellStatPrms;
    if (stream || params->nMaxCells != 1 || params->nMaxCellsPerSlot != 1 || params->enableUlRxBf
        || params->enableBatchedMemcpy || params->pOutInfo || params->pDbg || params->pipelineDelayUs
        || params->pipelineMode != PUCCH_PIPELINE_FULL || params->pipelineData.pPostPolarData || params->uciOutputMode > 1
        || (params->polarDcdrListSz && params->polarDcdrListSz != 1 && params->polarDcdrListSz != 2
            && params->polarDcdrListSz != 4 && params->polarDcdrListSz != 8)
        || cell.mu != 1 || !cell.nRxAnt || cell.nRxAnt > MaxRx || !cell.nPrbUlBwp || cell.nPrbUlBwp > 275)
        return CUPHY_STATUS_UNSUPPORTED_CONFIG;
    const char *assets = std::getenv("AERIAL_XSAI_PUCCH_ASSETS");
    if (!assets || !*assets)
        return CUPHY_STATUS_INVALID_ARGUMENT;
    try {
        auto instance = std::make_unique<cuphyPucchRx>(assets);
        instance->subcarriers = Tones * cell.nPrbUlBwp;
        instance->antennas = cell.nRxAnt;
        if (params->polarDcdrListSz)
            instance->list_size = params->polarDcdrListSz;
        *handle = instance.release();
        return CUPHY_STATUS_SUCCESS;
    } catch (const std::bad_alloc &) {
        return CUPHY_STATUS_ALLOC_FAILED;
    } catch (const std::exception &) {
        return CUPHY_STATUS_INVALID_ARGUMENT;
    }
}

extern "C" cuphyStatus_t aerialXsaiSetPucchF4Occ(cuphyPucchRxHndl_t handle, unsigned length, unsigned index)
{
    const PucchF4Occ occ{length, index};
    if (!handle || handle->configured || !occ.valid())
        return CUPHY_STATUS_INVALID_ARGUMENT;
    handle->f4_occ = occ;
    return CUPHY_STATUS_SUCCESS;
}

cuphyStatus_t CUPHYWINAPI cuphySetupPucchRx(cuphyPucchRxHndl_t handle, cuphyPucchDynPrms_t *params,
                                          cuphyPucchBatchPrmHndl_t batch)
{
    if (!handle)
        return CUPHY_STATUS_INVALID_ARGUMENT;
    handle->configured = false;
    if (!params || !params->pCellGrpDynPrm || !params->pDataIn || !params->pDataOut)
        return CUPHY_STATUS_INVALID_ARGUMENT;
    if (batch || params->cuStream || params->procModeBmsk != PUCCH_PROC_MODE_FULL_SLOT || !params->cpuCopyOn
        || params->pDbg)
        return CUPHY_STATUS_NOT_SUPPORTED;
    if (params->pStatusOut)
        *params->pStatusOut = {CUPHY_PUCCH_STATUS_SUCCESS_OR_UNTRACKED_ISSUE, UINT16_MAX, UINT16_MAX};
    const auto &group = *params->pCellGrpDynPrm;
    const auto &out = *params->pDataOut;
    if (group.nCells != 1 || group.nF0Ucis > 1 || group.nF1Ucis > 1 || group.nF2Ucis > 1 || group.nF3Ucis > 1
        || group.nF4Ucis > 1 || out.pF2FrontEndLLRs || out.pF3FrontEndLLRs)
        return CUPHY_STATUS_UNSUPPORTED_CONFIG;
    if (!group.pCellPrms || !(group.nF0Ucis + group.nF1Ucis + group.nF2Ucis + group.nF3Ucis + group.nF4Ucis)
        || !params->pDataIn->pTDataRx
        || (group.nF0Ucis && (!group.pF0UciPrms || !out.pF0UcisOut))
        || (group.nF1Ucis && (!group.pF1UciPrms || !out.pF1UcisOut))
        || (group.nF2Ucis && (!group.pF2UciPrms || !out.pPucchF2OutOffsets || !out.pUciPayloads))
        || (group.nF3Ucis && (!group.pF3UciPrms || !out.pPucchF3OutOffsets || !out.pUciPayloads))
        || (group.nF4Ucis && (!group.pF4UciPrms || !out.pPucchF4OutOffsets || !out.pUciPayloads)))
        return CUPHY_STATUS_INVALID_ARGUMENT;
    const auto &cell = *group.pCellPrms;
    if (cell.cellPrmStatIdx || cell.cellPrmDynIdx || cell.slotNum >= SlotsPerFrame || cell.pucchHoppingId > 1023)
        return CUPHY_STATUS_UNSUPPORTED_CONFIG;
    const auto &tensor = *params->pDataIn->pTDataRx;
    if (!cpu_iq_tensor(tensor, CUPHY_C_16F, handle->subcarriers, SlotSymbols, handle->antennas))
        return CUPHY_STATUS_INVALID_ARGUMENT;

    const cuphyPucchUciPrm_t *formats[]{group.nF0Ucis ? group.pF0UciPrms : nullptr,
                                       group.nF1Ucis ? group.pF1UciPrms : nullptr,
                                       group.nF2Ucis ? group.pF2UciPrms : nullptr,
                                       group.nF3Ucis ? group.pF3UciPrms : nullptr,
                                       group.nF4Ucis ? group.pF4UciPrms : nullptr};
    for (unsigned i = 0; i < handle->requests.size(); ++i) {
        auto &request = handle->requests[i];
        request.scheduled = false;
        if (!formats[i])
            continue;
        const auto &u = *formats[i];
        const unsigned first_rb = unsigned(u.bwpStart) + u.startPrb, second_rb = unsigned(u.bwpStart) + u.secondHopPrb;
        if (u.formatType != i || u.cellPrmDynIdx || u.cellPrmStatIdx || u.uciOutputIdx || u.multiSlotTxIndicator
            || u.sequenceHopFlag || !u.prbSize || u.startSym + u.nSym > SlotSymbols
            || !u.nUplinkStreams || u.nUplinkStreams > handle->antennas || !std::isfinite(u.DTXthreshold)
            || first_rb + u.prbSize > handle->subcarriers / Tones || u.freqHopFlag > 1 || u.groupHopFlag > 1
            || (u.freqHopFlag && second_rb + u.prbSize > handle->subcarriers / Tones))
            return CUPHY_STATUS_UNSUPPORTED_CONFIG;
        if (i < 2 && (u.pi2Bpsk || u.prbSize != 1 || u.initialCyclicShift >= Tones || u.srFlag > 1
                      || u.bitLenSr > 1 || u.bitLenHarq > 2 || (!u.bitLenHarq && !u.srFlag) || u.AddDmrsFlag
                      || u.bitLenCsiPart1 || u.nBitsCsi2 || (u.DTXthreshold > CUPHY_DEFAULT_EXT_DTX_THRESHOLD && u.DTXthreshold < 0)))
            return CUPHY_STATUS_UNSUPPORTED_CONFIG;
        if ((i == 0 && (!u.nSym || u.nSym > 2 || (u.freqHopFlag && u.nSym != 2) || u.timeDomainOccIdx))
            || (i == 1 && (u.nSym < 4 || u.timeDomainOccIdx >= u.nSym / 2 || u.freqHopFlag || u.groupHopFlag))
            || (i >= 2 && !pucch_long_supported(u, handle->f4_occ)))
            return CUPHY_STATUS_UNSUPPORTED_CONFIG;
        const unsigned width = Tones * u.prbSize;
        try {
            request.samples.resize(u.nSym * u.nUplinkStreams * width);
        } catch (const std::bad_alloc &) {
            return CUPHY_STATUS_ALLOC_FAILED;
        }
        const auto *source = static_cast<const std::byte *>(tensor.pAddr);
        for (unsigned s = 0; s < u.nSym; ++s) {
            const unsigned rb = s && u.freqHopFlag ? second_rb : first_rb;
            for (unsigned r = 0; r < u.nUplinkStreams; ++r) {
                const size_t start = ((r * SlotSymbols + u.startSym + s) * handle->subcarriers + rb * Tones) * 4;
                for (unsigned k = 0; k < width; ++k) {
                    uint16_t iq[2];
                    std::memcpy(iq, source + start + k * 4, sizeof(iq));
                    if ((iq[0] & 0x7c00u) == 0x7c00u || (iq[1] & 0x7c00u) == 0x7c00u)
                        return CUPHY_STATUS_INVALID_ARGUMENT;
                    request.samples[(s * u.nUplinkStreams + r) * width + k] = {unpack_half(iq[0]), unpack_half(iq[1])};
                }
            }
        }
        request.uci = u;
        request.scheduled = true;
    }
    handle->slot = cell.slotNum;
    handle->hop_id = cell.pucchHoppingId;
    handle->output = out;
    handle->configured = true;
    return CUPHY_STATUS_SUCCESS;
}

cuphyStatus_t CUPHYWINAPI cuphyRunPucchRx(cuphyPucchRxHndl_t handle, uint64_t mode)
{
    if (!handle || !handle->configured)
        return CUPHY_STATUS_INVALID_ARGUMENT;
    if (mode != PUCCH_PROC_MODE_FULL_SLOT)
        return CUPHY_STATUS_NOT_SUPPORTED;
    handle->configured = false;
    try {
        std::array<cuphyPucchF0F1UciOut_t, 2> results{};
        std::array<PucchLongResult, 3> long_results{};
        for (unsigned i = 0; i < results.size(); ++i)
            if (handle->requests[i].scheduled)
                results[i] = decode(handle->tables, handle->slot, handle->hop_id, handle->requests[i]);
        for (unsigned i = 2; i < handle->requests.size(); ++i) {
            const auto &request = handle->requests[i];
            if (request.scheduled)
                long_results[i - 2] = pucch_decode_long(handle->long_tables, handle->slot, handle->hop_id,
                                                       request.uci, request.samples, handle->list_size, handle->f4_occ);
        }
        auto &out = handle->output;
        if (handle->requests[0].scheduled)
            *out.pF0UcisOut = results[0];
        if (handle->requests[1].scheduled)
            *out.pF1UcisOut = results[1];
        unsigned metric = 0, byte = 0, crc = 0;
        for (unsigned i = 2; i < handle->requests.size(); ++i)
            if (handle->requests[i].scheduled)
                write_long(out, metric++, crc, byte, handle->requests[i].uci, long_results[i - 2]);
        return CUPHY_STATUS_SUCCESS;
    } catch (const std::exception &) {
        return CUPHY_STATUS_INTERNAL_ERROR;
    }
}

cuphyStatus_t CUPHYWINAPI cuphyDestroyPucchRx(cuphyPucchRxHndl_t handle)
{
    if (!handle)
        return CUPHY_STATUS_INVALID_ARGUMENT;
    delete handle;
    return CUPHY_STATUS_SUCCESS;
}
