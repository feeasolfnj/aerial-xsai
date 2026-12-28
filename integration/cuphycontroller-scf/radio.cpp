/* SPDX-License-Identifier: Apache-2.0 */
#include "link.hpp"
#include "../../notebook/vx_spawn2.h"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdlib>
#include <stdexcept>

namespace aerial_link_fft_context {
CpuIndex blockIdx;
alignas(16) uint32_t cpu_local_words[2 * 256];
}

namespace aerial::offline {
namespace {
void check(cuphyStatus_t status, const char *call)
{
    if (status != CUPHY_STATUS_SUCCESS)
        throw std::runtime_error(std::string(call) + " status=" + std::to_string(status));
}

IQ multiply(IQ left, IQ right)
{
    return {left.r * right.r - left.i * right.i, left.r * right.i + left.i * right.r};
}

uint32_t fp16_iq(IQ sample)
{
    // The software channel only generates finite, unit-range samples.
    const auto half = [](float x) {
        const uint32_t bits = std::bit_cast<uint32_t>(x);
        const uint32_t sign = (bits >> 16) & 0x8000u;
        const int exp = int((bits >> 23) & 255u) - 127;
        const unsigned mantissa = bits & 0x7fffffu;
        if (exp < -25)
            return sign;
        const unsigned shift = exp < -14 ? unsigned(-exp - 1) : 13u;
        const unsigned sig = mantissa | (exp < -14 ? 0x800000u : 0);
        const unsigned rounded = (sig + (1u << (shift - 1)) - 1u + ((sig >> shift) & 1u)) >> shift;
        return sign | (exp < -14 ? rounded : (unsigned(exp + 15) << 10) + rounded);
    };
    return half(sample.r) | (half(sample.i) << 16);
}

} // namespace

std::vector<uint32_t> cyclic_prefix(unsigned fft_size)
{
    std::vector<uint32_t> prefix(14, fft_size * 9 / 128);
    prefix.front() = fft_size * 11 / 128;
    return prefix;
}

CpuPhy::~CpuPhy()
{
    if (rx_) cuphyDestroyPuschRx(rx_);
    if (tx_) cuphyDestroyPdschTx(tx_);
    if (ul_grid_) cuphyDestroyTensorDescriptor(ul_grid_);
    if (dl_grid_) cuphyDestroyTensorDescriptor(dl_grid_);
}

void CpuPhy::start(const char *rx_assets, const char *tx_tables)
{
    if (rx_ || tx_)
        throw std::logic_error("CPU PHY already started");
    if (setenv("AERIAL_XSAI_PUSCH_ASSETS", rx_assets, 1) || setenv("AERIAL_XSAI_PDSCH_ASSETS", tx_tables, 1))
        throw std::runtime_error("Cannot configure cuPHY CPU assets");
    check(cuphyCreateTensorDescriptor(&ul_grid_), "Create uplink tensor");
    check(cuphyCreateTensorDescriptor(&dl_grid_), "Create downlink tensor");
    const int ul_shape[]{F, NS, NR}, dl_shape[]{pdsch::Carrier, 14, 1};
    check(cuphySetTensorDescriptor(ul_grid_, CUPHY_C_16F, 3, ul_shape, nullptr, 0), "Set uplink tensor");
    check(cuphySetTensorDescriptor(dl_grid_, CUPHY_C_32F, 3, dl_shape, nullptr, 0), "Set downlink tensor");

    cuphyCellStatPrm_t cell{};
    cell.mu = 1;
    cell.nRxAnt = NR;
    cell.nPrbUlBwp = RB;
    cell.nTxAnt = 1;
    cell.nPrbDlBwp = pdsch::Carrier / 12;
    cuphyPuschStatPrms_t rx{};
    rx.pCellStatPrms = &cell;
    rx.nMaxCells = rx.nMaxCellsPerSlot = rx.nMaxTbs = 1;
    rx.nMaxCbsPerTb = rx.nMaxTotCbs = CB;
    rx.nMaxRx = NR;
    rx.nMaxPrb = RB;
    check(cuphyCreatePuschRx(&rx_, &rx, nullptr), "CreatePuschRx");

    cuphyPdschStatPrms_t tx{};
    tx.pCellStatPrms = &cell;
    tx.nCells = tx.nMaxCellsPerSlot = tx.nMaxUesPerCellGroup = 1;
    tx.nMaxCBsPerTB = 2;
    tx.nMaxPrb = cell.nPrbDlBwp;
    tx.pipeline_processing_mode = PDSCH_FULL_PROCESSING;
    check(cuphyCreatePdschTx(&tx_, &tx), "CreatePdschTx");
}

std::vector<uint32_t> CpuPhy::downlink(const pdsch::Config &cfg, DlPayload &payload) const
{
    if (cfg.packed_fp16)
        throw std::invalid_argument("The simulated downlink uses FP32 grids");
    std::vector<uint32_t> grid(2 * pdsch::GridSamples);
    cuphyTensorPrm_t tensor{dl_grid_, grid.data()};
    cuphyPdschCellDynPrm_t cell{};
    cell.slotNum = cfg.slot;
    cuphyPdschDmrsPrm_t dmrs{};
    dmrs.nDmrsCdmGrpsNoData = 1;
    uint16_t index = 0;
    cuphyPdschUeGrpPrm_t allocation{};
    allocation.pCellPrm = &cell;
    allocation.pDmrsDynPrm = &dmrs;
    allocation.resourceAlloc = 1;
    allocation.nPrb = DlTones / 12;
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
    cw.rv = cfg.rv;
    cw.tbSize = payload.size();
    cuphyPdschCellGrpDynPrm_t group{};
    group.nCells = group.nUeGrps = group.nUes = group.nCws = 1;
    group.pCellPrms = &cell;
    group.pUeGrpPrms = &allocation;
    group.pUePrms = &ue;
    group.pCwPrms = &cw;
    auto *tb = payload.data();
    cuphyPdschDataIn_t input{};
    input.pTbInput = &tb;
    input.pBufferType = cuphyPdschDataIn_t::CPU_BUFFER;
    cuphyPdschDataOut_t output{};
    output.pTDataTx = &tensor;
    cuphyPdschDynPrms_t params{};
    params.pCellGrpDynPrm = &group;
    params.pDataIn = &input;
    params.pDataOut = &output;
    params.procModeBmsk = PDSCH_PROC_MODE_NO_GRAPHS;
    check(cuphySetupPdschTx(tx_, &params, nullptr), "SetupPdschTx");
    check(cuphyRunPdschTx(tx_, params.procModeBmsk), "RunPdschTx");
    return grid;
}

Decoded<UlPayload> CpuPhy::uplink(SlotId at, const UlGrant &grant, const decltype(Buffers::iq) &samples) const
{
    cuphyTensorPrm_t tensor{ul_grid_, const_cast<uint32_t *>(samples.data())};
    cuphyPuschCellDynPrm_t cell{};
    cell.slotNum = at.slot;
    cuphyPuschDmrsPrm_t dmrs{};
    dmrs.nDmrsCdmGrpsNoData = 2;
    dmrs.dmrsScrmId = grant.dmrs_id;
    cuphyPuschUeGrpPrm_t allocation{};
    allocation.pCellPrm = &cell;
    allocation.pDmrsDynPrm = &dmrs;
    allocation.nPrb = RB;
    allocation.nUplinkStreams = NR;
    allocation.puschStartSym = pusch_slot::FirstSymbol;
    allocation.nPuschSym = pusch_slot::Symbols;
    allocation.dmrsSymLocBmsk = pusch_slot::DmrsMask;
    allocation.nUes = 1;
    cuphyPuschUePrm_t ue{};
    ue.pUeGrpPrm = &allocation;
    ue.pduBitmap = 17;
    ue.mcsIndex = MCS;
    ue.targetCodeRate = RATE10;
    ue.qamModOrder = QM;
    ue.TBSize = UlPayload{}.size();
    ue.rnti = grant.rnti;
    ue.dataScramId = grant.data_id;
    ue.scid = grant.scid;
    ue.nUeLayers = 1;
    ue.dmrsPortBmsk = 1;
    ue.harqProcessId = grant.harq;
    ue.rv = grant.rv;
    ue.ndi = grant.ndi;
    cuphyPuschCellGrpDynPrm_t group{};
    group.nCells = group.nUeGrps = group.nUes = 1;
    group.pCellPrms = &cell;
    group.pUeGrpPrms = &allocation;
    group.pUePrms = &ue;
    cuphyPuschDataIn_t input{};
    input.pTDataRx = &tensor;
    Decoded<UlPayload> result;
    cuphyPuschDataOut_t output{};
    output.pTbCrcs = &result.crc;
    output.pTbPayloads = result.payload.data();
    cuphyPuschDynPrms_t params{};
    params.setupPhase = PUSCH_SETUP_PHASE_2;
    params.procModeBmsk = PUSCH_PROC_MODE_FULL_SLOT;
    params.pCellGrpDynPrm = &group;
    params.pDataIn = &input;
    params.pDataOut = &output;
    params.cpuCopyOn = 1;
    check(cuphySetupPuschRx(rx_, &params, nullptr), "SetupPuschRx");
    check(cuphyRunPuschRx(rx_, PUSCH_RUN_ALL_PHASES), "RunPuschRx");
    if (output.totNumTbs != 1 || output.totNumPayloadBytes != result.payload.size())
        throw std::runtime_error("Wrong cuPHY uplink output geometry");
    return result;
}

std::vector<IQ> SimulatedRu::downlink(SlotId at, const std::vector<uint32_t> &grid) const
{
    if (grid.size() != 2 * pdsch::GridSamples)
        throw std::invalid_argument("Invalid PDSCH transmit grid");
    std::vector<IQ> active;
    active.reserve(14 * DlTones);
    for (unsigned s = 0; s < 14; ++s)
        for (unsigned k = 0; k < DlTones; ++k) {
            const unsigned i = 2 * (s * pdsch::Carrier + k);
            // Erase PDSCH on the first HARQ attempt, while preserving its
            // symbol-zero PDCCH and therefore the UE's feedback assignment.
            active.push_back(at == SlotId{3, 1} && s ? IQ{}
                : IQ{std::bit_cast<float>(grid[i]), std::bit_cast<float>(grid[i + 1])});
        }
    const auto prefix = cyclic_prefix(DlFft);
    const auto received = fronthaul_.transfer(IqDirection::downlink, at.frame, at.slot, 0, 0, 14, 0, active);
    auto wave = ofdm_tx(received, DlFft, DlTones, prefix);
    for (auto &sample : wave)
        sample = multiply(sample, IQ{.73f, .29f});
    return ofdm_rx(wave, DlFft, DlTones, prefix);
}

decltype(Buffers::iq) SimulatedRu::uplink(SlotId at, const std::vector<IQ> &wave) const
{
    constexpr IQ gains[]{{.82f, .13f}, {.70f, -.23f}};
    static_assert(NR == std::size(gains));
    const auto prefix = cyclic_prefix(UlFft);
    std::vector<IQ> grid;
    grid.reserve(NR * NS * F);
    for (unsigned antenna = 0; antenna < NR; ++antenna) {
        auto samples = wave;
        for (auto &sample : samples)
            sample = multiply(sample, gains[antenna]);
        auto carrier = ofdm_rx(samples, UlFft, F, prefix);
        carrier = fronthaul_.transfer(IqDirection::uplink, at.frame, at.slot, antenna, 0, NS, 0, carrier);
        grid.insert(grid.end(), carrier.begin(), carrier.end());
    }
    decltype(Buffers::iq) result{};
    std::ranges::transform(grid, result.begin(), fp16_iq);
    return result;
}
} // namespace aerial::offline
