/* SPDX-License-Identifier: Apache-2.0 */
#include <cuphy_api.h>

#include "pusch_rx.hpp"
#include "../cuphy-cpu/tensor.hpp"
#ifdef AERIAL_PUSCH_CPU_UCI
#include "uci_backend.hpp"
#endif

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <utility>

static_assert(NR == 2 && CB == 1);

struct cuphyPuschRx {
    enum class State { idle, configured, decoded };
    struct HarqProcess {
        decltype(Buffers::soft) soft{};
        bool pending = false;
    };

    Buffers buffers{};
    std::array<HarqProcess, 16> harq{};
    cuphyPuschDataOut_t *output = nullptr;
    State state = State::idle;
    unsigned slot = 0;
    unsigned process_id = 0;
    unsigned rv = 0;
    bool new_data = true;
    bool has_data = true;
#ifdef AERIAL_PUSCH_CPU_UCI
    unsigned polar_list = 1;
    std::vector<std::vector<uint16_t>> csi2_maps;
    std::optional<PuschUci> uci;
    PuschUciResult uci_result;
#endif
};

// The serial kernel shim shares work-item coordinates and local memory.
static std::mutex kernel_mutex;

cuphyStatus_t CUPHYWINAPI cuphyCreatePuschRx(cuphyPuschRxHndl_t *handle,
                                           const cuphyPuschStatPrms_t *params,
                                           cudaStream_t stream)
{
    if (!handle)
        return CUPHY_STATUS_INVALID_ARGUMENT;
    *handle = nullptr;
    if (!params || !params->pCellStatPrms)
        return CUPHY_STATUS_INVALID_ARGUMENT;
    const auto &cell = *params->pCellStatPrms;
    if (stream || params->nMaxCells != 1 || params->nMaxCellsPerSlot != 1
        || params->nMaxTbs != 1 || params->nMaxCbsPerTb != CB || params->nMaxTotCbs != CB
        || params->nMaxRx != NR || params->nMaxPrb != RB
        || cell.nRxAnt != NR || cell.nPrbUlBwp != RB || cell.mu != 1)
        return CUPHY_STATUS_UNSUPPORTED_CONFIG;
    const char *assets = std::getenv("AERIAL_XSAI_PUSCH_ASSETS");
    if (!assets || !*assets)
        return CUPHY_STATUS_INVALID_ARGUMENT;
    try {
        auto instance = std::make_unique<cuphyPuschRx>();
        if (!load_rx_assets(instance->buffers, assets))
            return CUPHY_STATUS_INVALID_ARGUMENT;
#ifdef AERIAL_PUSCH_CPU_UCI
        if (params->polarDcdrListSz != 0 && params->polarDcdrListSz != 1
            && params->polarDcdrListSz != 2 && params->polarDcdrListSz != 4 && params->polarDcdrListSz != 8)
            return CUPHY_STATUS_UNSUPPORTED_CONFIG;
        instance->polar_list = std::max(1u, unsigned(params->polarDcdrListSz));
        if (params->enableCsiP2Fapiv3) {
            const auto *maps = cell.pPuschCellStatPrms;
            if (!maps || !maps->nCsi2Maps || !maps->pCsi2MapBuffer || !maps->pCsi2MapPrm)
                return CUPHY_STATUS_INVALID_ARGUMENT;
            for (unsigned i = 0; i < maps->nCsi2Maps; ++i) {
                const auto &m = maps->pCsi2MapPrm[i];
                if (!m.csi2MapSize || m.csi2MapStartIdx > CUPHY_CSI2_SIZE_MAP_BUFFER_SIZE_PER_CELL
                    || m.csi2MapSize > CUPHY_CSI2_SIZE_MAP_BUFFER_SIZE_PER_CELL - m.csi2MapStartIdx)
                    return CUPHY_STATUS_INVALID_ARGUMENT;
                const auto *first = maps->pCsi2MapBuffer + m.csi2MapStartIdx;
                instance->csi2_maps.emplace_back(first, first + m.csi2MapSize);
            }
        }
#endif
        *handle = instance.release();
        return CUPHY_STATUS_SUCCESS;
    } catch (const std::bad_alloc &) {
        return CUPHY_STATUS_ALLOC_FAILED;
    }
}

cuphyStatus_t CUPHYWINAPI cuphySetupPuschRx(cuphyPuschRxHndl_t handle,
                                          cuphyPuschDynPrms_t *params,
                                          const cuphyPuschBatchPrmHndl_t batch)
{
    if (!handle)
        return CUPHY_STATUS_INVALID_ARGUMENT;
    handle->output = nullptr;
    handle->state = cuphyPuschRx::State::idle;
    if (!params || !params->pCellGrpDynPrm || !params->pDataIn || !params->pDataOut)
        return CUPHY_STATUS_INVALID_ARGUMENT;
    if (batch || params->setupPhase != PUSCH_SETUP_PHASE_2
        || params->procModeBmsk != PUSCH_PROC_MODE_FULL_SLOT || !params->cpuCopyOn
        || params->phase1Stream || params->phase2Stream || params->pDataInOut || params->pDbg)
        return CUPHY_STATUS_NOT_SUPPORTED;
    const auto &group = *params->pCellGrpDynPrm;
    if (group.nCells != 1 || group.nUeGrps != 1 || group.nUes != 1)
        return CUPHY_STATUS_UNSUPPORTED_CONFIG;
    if (!group.pCellPrms || !group.pUeGrpPrms || !group.pUePrms || !params->pDataIn->pTDataRx)
        return CUPHY_STATUS_INVALID_ARGUMENT;
    const auto &cell = *group.pCellPrms;
    const auto &allocation = *group.pUeGrpPrms;
    const auto &ue = *group.pUePrms;
    if (allocation.pCellPrm != &cell || ue.pUeGrpPrm != &allocation || !allocation.pDmrsDynPrm)
        return CUPHY_STATUS_INVALID_ARGUMENT;
    const bool has_data = (ue.pduBitmap & 1u) != 0;
    if (cell.cellPrmStatIdx || cell.cellPrmDynIdx || cell.slotNum >= 20
        || allocation.startPrb || allocation.nPrb != RB || allocation.nUplinkStreams != NR
        || allocation.puschStartSym != pusch_slot::FirstSymbol || allocation.nPuschSym != pusch_slot::Symbols
        || allocation.dmrsSymLocBmsk != pusch_slot::DmrsMask || allocation.nUes != 1
        || allocation.pDmrsDynPrm->nDmrsCdmGrpsNoData != 2
        || ue.ueGrpIdx || ue.mcsIndex != MCS || ue.qamModOrder != QM || ue.TBSize != (has_data ? A / 8 : 0)
        || ue.nUeLayers != 1 || !ue.rnti || ue.dataScramId > 1023 || ue.scid > 1 || ue.dmrsPortBmsk != 1
        || ue.rv > 3 || ue.ndi > 1 || ue.harqProcessId >= handle->harq.size()
        || ue.enableTfPrcd || ue.i_lbrm)
        return CUPHY_STATUS_UNSUPPORTED_CONFIG;
    if (has_data && !ue.ndi && !handle->harq[ue.harqProcessId].pending)
        return CUPHY_STATUS_INVALID_ARGUMENT;
    const auto &iq = *params->pDataIn->pTDataRx;
    auto &output = *params->pDataOut;
    if (!cpu_iq_tensor(iq, CUPHY_C_16F, F, NS, NR) || (has_data && (!output.pTbCrcs || !output.pTbPayloads)))
        return CUPHY_STATUS_INVALID_ARGUMENT;
#ifdef AERIAL_PUSCH_CPU_UCI
    handle->uci.reset();
    if (ue.pUciPrms) {
        if (pusch_slot::FirstSymbol != 2 || pusch_slot::Symbols != 12 || pusch_slot::DmrsMask != 4)
            return CUPHY_STATUS_UNSUPPORTED_CONFIG;
        if (!(ue.pduBitmap & 2u) || bool(ue.pduBitmap & 16u) != has_data || (ue.pduBitmap & (4u | 8u))
            || ((ue.pduBitmap & 32u) && !ue.pUciPrms->nCsi2Reports))
            return CUPHY_STATUS_UNSUPPORTED_CONFIG;
        PuschUci cfg;
        try {
            if (!configure_pusch_uci(cfg, *ue.pUciPrms, handle->csi2_maps, has_data, ue.targetCodeRate))
                return CUPHY_STATUS_UNSUPPORTED_CONFIG;
        } catch (const std::bad_alloc &) {
            return CUPHY_STATUS_ALLOC_FAILED;
        }
        if (!output.pUciOnPuschOutOffsets || !output.pUciPayloads
            || (cfg.lengths[PuschUci::ack] && !output.HarqDetectionStatus)
            || (cfg.lengths[PuschUci::csi1] && !output.CsiP1DetectionStatus)
            || ((cfg.lengths[PuschUci::ack] > 11 || cfg.lengths[PuschUci::csi1] > 11) && !output.pUciCrcFlags)
            || (!cfg.csi2_reports.empty() && (!output.pNumCsi2Bits || !output.CsiP2DetectionStatus || !output.pUciCrcFlags)))
            return CUPHY_STATUS_INVALID_ARGUMENT;
        handle->uci = std::move(cfg);
    } else if (!has_data || (ue.pduBitmap & (2u | 32u))) {
        return CUPHY_STATUS_INVALID_ARGUMENT;
    }
#else
    if (!has_data || ue.pUciPrms || (ue.pduBitmap & (2u | 32u)))
        return CUPHY_STATUS_UNSUPPORTED_CONFIG;
#endif
    std::memcpy(handle->buffers.iq.data(), iq.pAddr, sizeof(handle->buffers.iq));
    handle->buffers.scrambling = {ue.rnti, ue.dataScramId, allocation.pDmrsDynPrm->dmrsScrmId, ue.scid};
    handle->slot = cell.slotNum;
    handle->process_id = ue.harqProcessId;
    handle->rv = ue.rv;
    handle->new_data = ue.ndi != 0;
    handle->has_data = has_data;
    handle->output = &output;
    handle->state = cuphyPuschRx::State::configured;
    return CUPHY_STATUS_SUCCESS;
}

cuphyStatus_t CUPHYWINAPI cuphyRunPuschRx(cuphyPuschRxHndl_t handle, cuphyPuschRunPhase_t phase)
{
    if (!handle)
        return CUPHY_STATUS_INVALID_ARGUMENT;
    if (phase != PUSCH_RUN_FULL_SLOT_PROC && phase != PUSCH_RUN_FULL_SLOT_COPY
        && phase != PUSCH_RUN_ALL_PHASES)
        return CUPHY_STATUS_NOT_SUPPORTED;
    const auto expected = phase == PUSCH_RUN_FULL_SLOT_COPY ? cuphyPuschRx::State::decoded
                                                            : cuphyPuschRx::State::configured;
    if (handle->state != expected)
        return CUPHY_STATUS_INVALID_ARGUMENT;
    auto &b = handle->buffers;
    if (phase != PUSCH_RUN_FULL_SLOT_COPY) {
        auto &harq = handle->harq[handle->process_id];
        if (handle->has_data && !handle->new_data)
            b.soft = harq.soft;
        const std::lock_guard lock(kernel_mutex);
        bool decoded = true;
#ifdef AERIAL_PUSCH_CPU_UCI
        if (handle->uci) {
            try {
                demodulate_pusch(b, handle->rv, handle->slot);
                handle->uci_result = receive_pusch_uci(b, *handle->uci, handle->polar_list);
            } catch (const std::bad_alloc &) {
                return CUPHY_STATUS_ALLOC_FAILED;
            } catch (const std::exception &) {
                return CUPHY_STATUS_INTERNAL_ERROR;
            }
            const unsigned sch_bits = handle->uci_result.sch_bits;
            if (sch_bits) {
                decode_pusch_ulsch(b, handle->rv, handle->slot, handle->new_data, sch_bits);
            } else if (handle->has_data) {
                b.recovered.fill(0);
                b.crc = 1;
                decoded = false;
            }
        } else
#endif
            receive(b, handle->rv, handle->slot, handle->new_data);
        if (handle->has_data && decoded) {
            harq.pending = b.crc != 0;
            if (harq.pending)
                harq.soft = b.soft;
        } else if (handle->has_data && handle->new_data) {
            harq.pending = false;
        }
        handle->state = cuphyPuschRx::State::decoded;
        if (phase == PUSCH_RUN_FULL_SLOT_PROC)
            return CUPHY_STATUS_SUCCESS;
    }
    auto &output = *handle->output;
    handle->output = nullptr;
    handle->state = cuphyPuschRx::State::idle;
    output.totNumTbs = handle->has_data ? 1 : 0;
    output.totNumCbs = handle->has_data ? CB : 0;
    output.totNumPayloadBytes = handle->has_data ? b.recovered.size() : 0;
    output.totNumUciSegs = 0;
#ifdef AERIAL_PUSCH_CPU_UCI
    if (handle->uci)
        copy_pusch_uci(*handle->uci, handle->uci_result, output);
#endif
    if (handle->has_data) {
        *output.pTbCrcs = b.crc;
        std::copy(b.recovered.begin(), b.recovered.end(), output.pTbPayloads);
        if (output.pStartOffsetsTbCrc)
            *output.pStartOffsetsTbCrc = 0;
        if (output.pStartOffsetsTbPayload)
            *output.pStartOffsetsTbPayload = 0;
    }
    return CUPHY_STATUS_SUCCESS;
}

cuphyStatus_t CUPHYWINAPI cuphyDestroyPuschRx(cuphyPuschRxHndl_t handle)
{
    if (!handle)
        return CUPHY_STATUS_INVALID_ARGUMENT;
    delete handle;
    return CUPHY_STATUS_SUCCESS;
}
