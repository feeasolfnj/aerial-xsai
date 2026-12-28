/* SPDX-License-Identifier: Apache-2.0 */
#include <cuphy_api.h>

#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <stdexcept>
#include <string>

void check_long_pucch(const char *path);

namespace {
void check(cuphyStatus_t status, const char *call)
{
    if (status != CUPHY_STATUS_SUCCESS)
        throw std::runtime_error(std::string(call) + " status=" + std::to_string(status));
}

template <class T>
void read(std::ifstream &input, T &value)
{
    if (!input.read(reinterpret_cast<char *>(&value), sizeof(value)))
        throw std::runtime_error("Truncated PUCCH fixture");
}

struct Handles {
    cuphyPucchRxHndl_t rx = nullptr;
    cuphyTensorDescriptor_t iq = nullptr;

    ~Handles()
    {
        if (rx)
            cuphyDestroyPucchRx(rx);
        if (iq)
            cuphyDestroyTensorDescriptor(iq);
    }
};

void run_case(std::ifstream &input, const Handles &handles, unsigned test)
{
    std::array<unsigned, 3> scenario;
    read(input, scenario);
    auto [slot, hopping_id, count] = scenario;
    if (!count || count > 2)
        throw std::runtime_error("Invalid PUCCH request count");
    cuphyPucchCellDynPrm_t cell{};
    cell.slotNum = slot;
    cell.pucchHoppingId = hopping_id;
    cuphyPucchCellGrpDynPrm_t group{};
    group.nCells = 1;
    group.pCellPrms = &cell;
    std::array<cuphyPucchUciPrm_t, 2> uci{};
    std::array<std::array<unsigned, 14>, 2> reference{};
    std::array<cuphyPucchF0F1UciOut_t, 2> result{};
    cuphyPucchDataOut_t output{};
    for (unsigned i = 0; i < count; ++i) {
        std::array<unsigned, 14> fields;
        read(input, fields);
        const auto format = fields[0];
        if (format > 1)
            throw std::runtime_error("Invalid PUCCH fixture format");
        reference[format] = fields;
        auto &u = uci[format];
        u.formatType = format;
        u.startSym = fields[1];
        u.nSym = fields[2];
        u.bwpStart = 1;
        u.startPrb = fields[3] - u.bwpStart;
        u.secondHopPrb = fields[5] ? fields[4] - u.bwpStart : 0;
        u.groupHopFlag = u.freqHopFlag = fields[5];
        u.initialCyclicShift = fields[6];
        u.timeDomainOccIdx = fields[7];
        u.bitLenHarq = fields[8];
        u.bitLenSr = u.srFlag = fields[9];
        u.nUplinkStreams = 2;
        u.prbSize = 1;
        u.rnti = 1234 + format;
        u.DTXthreshold = CUPHY_DEFAULT_EXT_DTX_THRESHOLD;
        if (format == 0) {
            group.nF0Ucis = 1;
            group.pF0UciPrms = &u;
            output.pF0UcisOut = &result[format];
        } else {
            group.nF1Ucis = 1;
            group.pF1UciPrms = &u;
            output.pF1UcisOut = &result[format];
        }
    }
    std::array<uint16_t, 2 * 14 * 48 * 2> grid;
    read(input, grid);
    cuphyTensorPrm_t tensor{handles.iq, grid.data()};
    cuphyPucchDataIn_t input_data{&tensor};
    cuphyPucchDynPrms_t params{};
    cuphyPucchStatusOut_t status{};
    params.procModeBmsk = PUCCH_PROC_MODE_FULL_SLOT;
    params.pCellGrpDynPrm = &group;
    params.pDataIn = &input_data;
    params.pDataOut = &output;
    params.cpuCopyOn = 1;
    params.pStatusOut = &status;

    check(cuphySetupPucchRx(handles.rx, &params, nullptr), "SetupPucchRx");
    if (test == 0) {
        uci[0].startPrb = 250;
        if (cuphySetupPucchRx(handles.rx, &params, nullptr) != CUPHY_STATUS_UNSUPPORTED_CONFIG
            || cuphyRunPucchRx(handles.rx, PUCCH_PROC_MODE_FULL_SLOT) != CUPHY_STATUS_INVALID_ARGUMENT)
            throw std::runtime_error("PUCCH accepted an invalid allocation or retained stale Setup");
        uci[0].startPrb = reference[0][3] - uci[0].bwpStart;
        check(cuphySetupPucchRx(handles.rx, &params, nullptr), "SetupPucchRx after invalid slot");
    }
    check(cuphyRunPucchRx(handles.rx, PUCCH_PROC_MODE_FULL_SLOT), "RunPucchRx");
    if (status.status != CUPHY_PUCCH_STATUS_SUCCESS_OR_UNTRACKED_ISSUE || status.ueIdx != UINT16_MAX)
        throw std::runtime_error("Unexpected PUCCH status metadata");
    if (cuphyRunPucchRx(handles.rx, PUCCH_PROC_MODE_FULL_SLOT) != CUPHY_STATUS_INVALID_ARGUMENT)
        throw std::runtime_error("PUCCH reused a processed slot without Setup");
    for (unsigned format = 0; format < 2; ++format) {
        if ((format == 0 && !group.nF0Ucis) || (format == 1 && !group.nF1Ucis))
            continue;
        const auto &expected = reference[format];
        const auto &actual = result[format];
        if (actual.NumHarq != expected[8] || actual.SRindication != expected[10]
            || actual.HarqconfidenceLevel != expected[11] || actual.SRconfidenceLevel != expected[11]
            || actual.HarqValues[0] != expected[12] || actual.HarqValues[1] != expected[13]
            || (!expected[11] && (!std::isfinite(actual.RSSI) || !std::isfinite(actual.RSRP)))
            || (expected[11] && actual.taEstMicroSec != 0.f))
            throw std::runtime_error("PUCCH HARQ, SR, DTX or metric mismatch");
        std::printf("XSAI_CUPHY_PUCCH_RX slot=%u format=%u harq_bits=%u values=%u,%u sr=%u dtx=%u\n",
                    slot, format, actual.NumHarq, actual.HarqValues[0], actual.HarqValues[1],
                    actual.SRindication, actual.HarqconfidenceLevel);
    }
}
} // namespace

int main(int argc, char **argv)
{
    if (argc != 3 && argc != 4) {
        std::fprintf(stderr, "Usage: %s ASSETS FIXTURE [LONG_FIXTURE]\n", argv[0]);
        return 2;
    }
    try {
        if (setenv("AERIAL_XSAI_PUCCH_ASSETS", argv[1], 1))
            throw std::runtime_error("Cannot configure PUCCH assets");
        std::ifstream input(argv[2], std::ios::binary);
        std::array<char, 8> magic;
        read(input, magic);
        if (std::string(magic.data(), magic.size()) != "XSAIPUC1")
            throw std::runtime_error("Invalid PUCCH fixture header");
        unsigned n;
        read(input, n);
        if (!n || n > 100)
            throw std::runtime_error("Invalid PUCCH fixture case count");

        Handles handles;
        check(cuphyCreateTensorDescriptor(&handles.iq), "CreateTensorDescriptor");
        const int dims[]{48, 14, 2};
        check(cuphySetTensorDescriptor(handles.iq, CUPHY_C_16F, 3, dims, nullptr, 0), "SetTensorDescriptor");
        cuphyCellStatPrm_t cell{};
        cell.nPrbUlBwp = 4;
        cell.nRxAnt = 2;
        cell.mu = 1;
        cuphyPucchStatPrms_t config{};
        config.nMaxCells = config.nMaxCellsPerSlot = 1;
        config.pCellStatPrms = &cell;
        check(cuphyCreatePucchRx(&handles.rx, &config, nullptr), "CreatePucchRx");
        for (unsigned test = 0; test < n; ++test)
            run_case(input, handles, test);
        if (input.peek() != EOF)
            throw std::runtime_error("Trailing PUCCH fixture data");
        std::printf("XSAI_CUPHY_PUCCH_PASS handle=1 slots=%u\n", n);
        if (argc == 4)
            check_long_pucch(argv[3]);
        return 0;
    } catch (const std::exception &error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
