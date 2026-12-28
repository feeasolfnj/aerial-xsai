/* SPDX-License-Identifier: Apache-2.0 */
#include "tx.hpp"
#include <cuphy_api.h>

#include <bit>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <stdexcept>
#include <vector>

namespace fs = std::filesystem;
using namespace aerial::pdsch;

template<class T>
void read(const fs::path &path, std::span<T> output)
{
    std::ifstream file(path, std::ios::binary);
    if (!file.read(reinterpret_cast<char *>(output.data()), output.size_bytes()) || file.peek() != EOF)
        throw std::runtime_error("Invalid PDSCH fixture " + path.string());
}

void check(cuphyStatus_t status, const char *call)
{
    if (status != CUPHY_STATUS_SUCCESS)
        throw std::runtime_error(std::string(call) + " status=" + std::to_string(status));
}

struct PdschHandles {
    cuphyPdschTxHndl_t tx = nullptr;
    cuphyTensorDescriptor_t grid = nullptr;

    ~PdschHandles()
    {
        if (tx)
            cuphyDestroyPdschTx(tx);
        if (grid)
            cuphyDestroyTensorDescriptor(grid);
    }
};

void verify(const PdschHandles &handles, const Config &cfg, const fs::path &directory)
{
    std::array<uint8_t, PayloadBytes> payload;
    read(directory / "payload.bin", std::span<uint8_t>(payload));
    std::vector<uint32_t> grid(GridSamples * (cfg.packed_fp16 ? 1 : 2));
    for (unsigned re = 0; re < GridSamples; ++re) {
        if (cfg.packed_fp16)
            grid[re] = 0xb0003400u; // complex (0.25, -0.125)
        else {
            grid[2 * re] = std::bit_cast<uint32_t>(0.25f);
            grid[2 * re + 1] = std::bit_cast<uint32_t>(-0.125f);
        }
    }
    auto original = grid;
    std::vector<uint32_t> reference(grid.size());
    read(directory / "grid.bin", std::span<uint32_t>(reference));
    const int shape[]{Carrier, 14, 1};
    check(cuphySetTensorDescriptor(handles.grid, cfg.packed_fp16 ? CUPHY_C_16F : CUPHY_C_32F,
                                   3, shape, nullptr, 0), "SetTensorDescriptor");
    cuphyTensorPrm_t tensor{handles.grid, grid.data()};
    cuphyPdschCellDynPrm_t cell{};
    cell.slotNum = cfg.slot;
    cuphyPdschDmrsPrm_t dmrs{};
    dmrs.nDmrsCdmGrpsNoData = 1;
    uint16_t index = 0;
    cuphyPdschUeGrpPrm_t allocation{};
    allocation.pCellPrm = &cell;
    allocation.pDmrsDynPrm = &dmrs;
    allocation.resourceAlloc = 1;
    allocation.nPrb = 50;
    allocation.nPdschSym = 13;
    allocation.pdschStartSym = cfg.start_symbol;
    allocation.dmrsSymLocBmsk = cfg.dmrs_mask;
    allocation.nUes = 1;
    allocation.pUePrmIdxs = &index;
    cuphyPdschUePrm_t ue{};
    ue.pUeGrpPrm = &allocation;
    ue.dmrsPortBmsk = 1;
    ue.nUeLayers = ue.nCw = 1;
    ue.pCwIdxs = &index;
    ue.rnti = cfg.rnti;
    ue.dataScramId = cfg.data_id;
    ue.dmrsScrmId = cfg.dmrs_id;
    ue.scid = cfg.scid;
    ue.beta_qam = cfg.beta_data;
    ue.beta_dmrs = cfg.beta_dmrs;
    cuphyPdschCwPrm_t cw{};
    cw.pUePrm = &ue;
    cw.mcsIndex = 14;
    cw.targetCodeRate = 5530;
    cw.qamModOrder = 4;
    cw.tbSize = PayloadBytes;
    cuphyPdschCellGrpDynPrm_t group{};
    group.nCells = group.nUeGrps = group.nUes = group.nCws = 1;
    group.pCellPrms = &cell;
    group.pUeGrpPrms = &allocation;
    group.pUePrms = &ue;
    group.pCwPrms = &cw;
    uint8_t *input_payload = payload.data();
    cuphyPdschDataIn_t input{};
    input.pTbInput = &input_payload;
    input.pBufferType = cuphyPdschDataIn_t::CPU_BUFFER;
    cuphyPdschDataOut_t output{};
    output.pTDataTx = &tensor;
    cuphyPdschDynPrms_t params{};
    params.pCellGrpDynPrm = &group;
    params.pDataIn = &input;
    params.pDataOut = &output;
    params.procModeBmsk = PDSCH_PROC_MODE_NO_GRAPHS;
    check(cuphySetupPdschTx(handles.tx, &params, nullptr), "SetupPdschTx");
    check(cuphyRunPdschTx(handles.tx, params.procModeBmsk), "RunPdschTx");
    if (cuphyRunPdschTx(handles.tx, params.procModeBmsk) != CUPHY_STATUS_INVALID_ARGUMENT)
        throw std::runtime_error("PDSCH used stale slot after Run");
    size_t damaged_unallocated = 0, differences = 0;
    const unsigned words = cfg.packed_fp16 ? 1 : 2;
    for (size_t i = 0; i < grid.size(); ++i) {
        differences += grid[i] != reference[i];
        const unsigned re = i / words, symbol = re / Carrier, sc = re % Carrier;
        if (symbol < cfg.start_symbol || symbol >= cfg.start_symbol + 13 || sc >= 600)
            damaged_unallocated += grid[i] != original[i];
    }
    std::printf("XSAI_PDSCH_GRID format=%s payload_bytes=%u words=%zu differences=%zu unallocated_changed=%zu\n",
                cfg.packed_fp16 ? "FP16" : "FP32", PayloadBytes, grid.size(), differences, damaged_unallocated);
    if (differences || damaged_unallocated)
        throw std::runtime_error("PDSCH grid differs from the independent reference");
}

int main(int argc, char **argv)
{
    if (argc != 3) {
        std::fprintf(stderr, "Usage: %s TABLE_DIR FIXTURE_DIR\n", argv[0]);
        return 2;
    }
    try {
        if (setenv("AERIAL_XSAI_PDSCH_ASSETS", argv[1], 1))
            throw std::runtime_error("Cannot configure PDSCH assets");
        PdschHandles handles;
        check(cuphyCreateTensorDescriptor(&handles.grid), "CreateTensorDescriptor");
        cuphyCellStatPrm_t cell{};
        cell.nTxAnt = 1;
        cell.nPrbDlBwp = 106;
        cell.mu = 1;
        cuphyPdschStatPrms_t config{};
        config.nCells = config.nMaxCellsPerSlot = config.nMaxUesPerCellGroup = 1;
        config.nMaxCBsPerTB = 2;
        config.nMaxPrb = 106;
        config.pCellStatPrms = &cell;
        config.pipeline_processing_mode = PDSCH_FULL_PROCESSING;
        check(cuphyCreatePdschTx(&handles.tx, &config), "CreatePdschTx");
        const fs::path fixtures(argv[2]);
        verify(handles, Config{0, 0, (1u << 2) | (1u << 7) | (1u << 11), 41, 0, 1234, 41, 1.f, 1.f, false},
               fixtures / "pdsch32");
        verify(handles, Config{5, 1, (1u << 3) | (1u << 8) | (1u << 12), 123, 1, 4321, 17, .8f, 1.25f, true},
               fixtures / "pdsch16");
        std::puts("XSAI_PDSCH_TX_PASS profiles=2");
        return 0;
    } catch (const std::exception &e) {
        std::fprintf(stderr, "%s\n", e.what());
        return 1;
    }
}
