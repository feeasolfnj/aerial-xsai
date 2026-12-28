/* SPDX-License-Identifier: Apache-2.0 */
#include <cuphy_api.h>

#include "../integration/cuphy-cpu/tensor.hpp"
#include "tx.hpp"

#include <bit>
#include <cmath>
#include <cstdlib>
#include <memory>
#include <new>
#include <stdexcept>

namespace pdsch = aerial::pdsch;

struct cuphyPdschTx {
    pdsch::Tables tables;
    pdsch::Config config{};
    std::span<const uint8_t> payload;
    std::span<uint32_t> grid;
};

cuphyStatus_t CUPHYWINAPI cuphyCreatePdschTx(cuphyPdschTxHndl_t *handle,
                                           const cuphyPdschStatPrms_t *config)
{
    if (!handle)
        return CUPHY_STATUS_INVALID_ARGUMENT;
    *handle = nullptr;
    if (!config || !config->pCellStatPrms)
        return CUPHY_STATUS_INVALID_ARGUMENT;
    const auto &cell = *config->pCellStatPrms;
    if (config->nCells != 1 || config->nMaxCellsPerSlot != 1 || config->nMaxUesPerCellGroup != 1
        || config->nMaxCBsPerTB != 2 || config->nMaxPrb != 106 || cell.nTxAnt != 1
        || cell.nPrbDlBwp != 106 || cell.mu != 1 || config->pipeline_processing_mode != PDSCH_FULL_PROCESSING
        || config->read_TB_CRC || config->enableBatchedMemcpy || config->pOutInfo || config->pDbg)
        return CUPHY_STATUS_UNSUPPORTED_CONFIG;
    const char *assets = std::getenv("AERIAL_XSAI_PDSCH_ASSETS");
    if (!assets || !*assets)
        return CUPHY_STATUS_INVALID_ARGUMENT;
    try {
        auto tx = std::make_unique<cuphyPdschTx>();
        tx->tables = pdsch::load_tables(assets);
        *handle = tx.release();
        return CUPHY_STATUS_SUCCESS;
    } catch (const std::bad_alloc &) {
        return CUPHY_STATUS_ALLOC_FAILED;
    } catch (const std::exception &) {
        return CUPHY_STATUS_INVALID_ARGUMENT;
    }
}

static bool supported_mode(uint64_t mode)
{
    return mode == PDSCH_PROC_MODE_NO_GRAPHS || mode == PDSCH_INTER_CELL_BATCHING;
}

cuphyStatus_t CUPHYWINAPI cuphySetupPdschTx(cuphyPdschTxHndl_t handle,
                                          cuphyPdschDynPrms_t *params,
                                          cuphyPdschBatchPrmHndl_t batch)
{
    if (!handle)
        return CUPHY_STATUS_INVALID_ARGUMENT;
    handle->grid = {};
    handle->payload = {};
    if (!params || !params->pCellGrpDynPrm || !params->pDataIn || !params->pDataOut)
        return CUPHY_STATUS_INVALID_ARGUMENT;
    if (batch || params->cuStream || !supported_mode(params->procModeBmsk)
        || params->pTbCRCDataIn || params->pPostFecDataIn)
        return CUPHY_STATUS_NOT_SUPPORTED;
    const auto &group = *params->pCellGrpDynPrm;
    if (group.nCells != 1 || group.nUeGrps != 1 || group.nUes != 1 || group.nCws != 1
        || group.nCsiRsPrms || group.nPrecodingMatrices)
        return CUPHY_STATUS_UNSUPPORTED_CONFIG;
    if (!group.pCellPrms || !group.pUeGrpPrms || !group.pUePrms || !group.pCwPrms)
        return CUPHY_STATUS_INVALID_ARGUMENT;
    const auto &cell = *group.pCellPrms;
    const auto &allocation = *group.pUeGrpPrms;
    const auto &ue = *group.pUePrms;
    const auto &cw = *group.pCwPrms;
    if (allocation.pCellPrm != &cell || ue.pUeGrpPrm != &allocation || cw.pUePrm != &ue
        || !allocation.pDmrsDynPrm || !allocation.pUePrmIdxs || !ue.pCwIdxs)
        return CUPHY_STATUS_INVALID_ARGUMENT;
    const unsigned symbols = cell.nPdschSym ? cell.nPdschSym : allocation.nPdschSym;
    const unsigned start = cell.nPdschSym ? cell.pdschStartSym : allocation.pdschStartSym;
    const unsigned mask = cell.dmrsSymLocBmsk ? cell.dmrsSymLocBmsk : allocation.dmrsSymLocBmsk;
    if (cell.cellPrmStatIdx || cell.cellPrmDynIdx || cell.testModel || cell.nCsiRsPrms || cell.slotNum >= 20
        || allocation.startPrb || allocation.nPrb != 50 || allocation.resourceAlloc != 1
        || allocation.pDmrsDynPrm->nDmrsCdmGrpsNoData != 1 || allocation.nUes != 1
        || *allocation.pUePrmIdxs || ue.nUeLayers != 1 || ue.nCw != 1 || *ue.pCwIdxs
        || ue.BWPStart || ue.refPoint || ue.enablePrcdBf || ue.nlAbove16 || ue.dmrsPortBmsk != 1
        || ue.scid > 1 || ue.dataScramId > 1023 || cw.rv > 3 || cw.mcsTableIndex || cw.n_PRB_LBRM
        || cw.mcsIndex != 14 || cw.targetCodeRate != 5530 || cw.qamModOrder != 4
        || cw.tbSize != pdsch::PayloadBytes || cw.tbStartOffset
        || symbols != 13 || start > 1 || std::popcount(mask) != 3 || (mask & ~(0x1fffu << start)))
        return CUPHY_STATUS_UNSUPPORTED_CONFIG;
    if (!std::isfinite(ue.beta_qam) || !std::isfinite(ue.beta_dmrs) || ue.beta_qam <= 0 || ue.beta_dmrs <= 0)
        return CUPHY_STATUS_VALUE_OUT_OF_RANGE;
    const auto &input = *params->pDataIn;
    const auto *grid = params->pDataOut->pTDataTx;
    if (input.pBufferType != cuphyPdschDataIn_t::CPU_BUFFER || !input.pTbInput || !input.pTbInput[0] || !grid)
        return CUPHY_STATUS_INVALID_ARGUMENT;
    const bool half = cpu_iq_tensor(*grid, CUPHY_C_16F, pdsch::Carrier, 14, 1);
    if (!half && !cpu_iq_tensor(*grid, CUPHY_C_32F, pdsch::Carrier, 14, 1))
        return CUPHY_STATUS_UNSUPPORTED_LAYOUT;
    if (reinterpret_cast<uintptr_t>(grid->pAddr) % alignof(uint32_t))
        return CUPHY_STATUS_UNSUPPORTED_ALIGNMENT;

    handle->config = {cell.slotNum, start, mask, ue.dmrsScrmId, ue.scid, ue.rnti, ue.dataScramId,
                      ue.beta_qam, ue.beta_dmrs, half, cw.rv};
    handle->payload = {input.pTbInput[0], pdsch::PayloadBytes};
    handle->grid = {static_cast<uint32_t *>(grid->pAddr), pdsch::GridSamples * (half ? 1u : 2u)};
    if (group.pCellMetrics) {
        group.pCellMetrics[0].nTBs = 1;
        group.pCellMetrics[0].tbSize = pdsch::PayloadBytes;
    }
    if (params->pStatusInfo) {
        params->pStatusInfo->status = CUPHY_PDSCH_STATUS_SUCCESS_OR_UNTRACKED_ISSUE;
        params->pStatusInfo->ueIdx = UINT16_MAX;
        params->pStatusInfo->cellPrmStatIdx = UINT16_MAX;
    }
    return CUPHY_STATUS_SUCCESS;
}

cuphyStatus_t CUPHYWINAPI cuphyRunPdschTx(cuphyPdschTxHndl_t handle, uint64_t mode)
{
    if (!handle)
        return CUPHY_STATUS_INVALID_ARGUMENT;
    if (!supported_mode(mode))
        return CUPHY_STATUS_NOT_SUPPORTED;
    if (handle->grid.empty())
        return CUPHY_STATUS_INVALID_ARGUMENT;
    auto grid = handle->grid;
    handle->grid = {};
    try {
        pdsch::transmit(handle->tables, handle->config, handle->payload, grid);
        return CUPHY_STATUS_SUCCESS;
    } catch (const std::invalid_argument &) {
        return CUPHY_STATUS_UNSUPPORTED_CONFIG;
    } catch (const std::exception &) {
        return CUPHY_STATUS_INTERNAL_ERROR;
    }
}

cuphyStatus_t CUPHYWINAPI cuphyDestroyPdschTx(cuphyPdschTxHndl_t handle)
{
    if (!handle)
        return CUPHY_STATUS_INVALID_ARGUMENT;
    delete handle;
    return CUPHY_STATUS_SUCCESS;
}
