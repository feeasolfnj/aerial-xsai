/* SPDX-License-Identifier: Apache-2.0 */
#include <cuphy_api.h>

#include "pusch_rx.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {
namespace fs = std::filesystem;
using Payload = std::array<uint8_t, A / 8>;
using IQ = std::array<uint32_t, NR * NS * F>;

template<class T>
T read(const fs::path &path)
{
    T value{};
    std::ifstream file(path, std::ios::binary);
    if (!file.read(reinterpret_cast<char *>(&value), sizeof(value)) || file.peek() != EOF)
        throw std::runtime_error("Invalid capture file " + path.string());
    return value;
}

void check(cuphyStatus_t status, const char *call)
{
    if (status != CUPHY_STATUS_SUCCESS)
        throw std::runtime_error(std::string(call) + " status=" + std::to_string(status));
}

struct Handles {
    cuphyPuschRxHndl_t rx = nullptr;
    cuphyTensorDescriptor_t iq = nullptr;

    ~Handles()
    {
        if (rx)
            cuphyDestroyPuschRx(rx);
        if (iq)
            cuphyDestroyTensorDescriptor(iq);
    }
};

unsigned errors(const Payload &a, const Payload &b)
{
    unsigned sum = 0;
    for (size_t i = 0; i < a.size(); ++i)
        sum += std::popcount(unsigned(a[i] ^ b[i]));
    return sum;
}

struct Slot {
    IQ iq;
    uint32_t crc = UINT32_MAX;
    Payload payload{};
    cuphyPuschCellDynPrm_t cell{};
    cuphyPuschDmrsPrm_t dmrs{};
    cuphyPuschUeGrpPrm_t allocation{};
    cuphyPuschUePrm_t ue{};
    cuphyPuschCellGrpDynPrm_t group{};
    cuphyTensorPrm_t tensor{};
    cuphyPuschDataIn_t input{};
    cuphyPuschDataOut_t output{};
    cuphyPuschDynPrms_t params{};

    Slot(const fs::path &dir, uint32_t slot, cuphyTensorDescriptor_t descriptor)
        : Slot(read<IQ>(dir / "iq.bin"), slot, descriptor)
    {}

    Slot(const IQ &samples, uint32_t slot, cuphyTensorDescriptor_t descriptor)
        : iq(samples)
    {
        if (slot >= 20)
            throw std::runtime_error("Invalid 30 kHz capture slot");
        cell.slotNum = slot;
        dmrs.nDmrsCdmGrpsNoData = 2;
        dmrs.dmrsScrmId = 41;
        allocation.pCellPrm = &cell;
        allocation.pDmrsDynPrm = &dmrs;
        allocation.nPrb = RB;
        allocation.nUplinkStreams = NR;
        allocation.puschStartSym = 2;
        allocation.nPuschSym = 12;
        allocation.dmrsSymLocBmsk = 4;
        allocation.nUes = 1;
        ue.pUeGrpPrm = &allocation;
        ue.pduBitmap = 17;
        ue.mcsIndex = MCS;
        ue.targetCodeRate = RATE10;
        ue.qamModOrder = QM;
        ue.TBSize = payload.size();
        ue.rnti = 1234;
        ue.nUeLayers = 1;
        ue.dmrsPortBmsk = 1;
        ue.ndi = 1;
        group.nCells = group.nUeGrps = group.nUes = 1;
        group.pCellPrms = &cell;
        group.pUeGrpPrms = &allocation;
        group.pUePrms = &ue;
        tensor = {descriptor, iq.data()};
        input.pTDataRx = &tensor;
        output.pTbCrcs = &crc;
        output.pTbPayloads = payload.data();
        params.setupPhase = PUSCH_SETUP_PHASE_2;
        params.procModeBmsk = PUSCH_PROC_MODE_FULL_SLOT;
        params.pCellGrpDynPrm = &group;
        params.pDataIn = &input;
        params.pDataOut = &output;
        params.cpuCopyOn = 1;
    }
};

#ifdef AERIAL_PUSCH_CPU_UCI
constexpr std::array<uint16_t, 10> Csi2Sizes{8, 12, 16, 20, 6, 10, 12, 18, 4, 8};
#endif

void create_handles(Handles &handles, [[maybe_unused]] bool uci = false)
{
    check(cuphyCreateTensorDescriptor(&handles.iq), "CreateTensorDescriptor");
    const int dimensions[]{F, NS, NR};
    const int strides[]{1, F, NS * F};
    check(cuphySetTensorDescriptor(handles.iq, CUPHY_C_16F, 3, dimensions, strides, 0), "SetTensorDescriptor");
    cuphyCellStatPrm_t cell{};
    cell.mu = 1;
    cell.nRxAnt = NR;
    cell.nPrbUlBwp = RB;
    cuphyPuschStatPrms_t config{};
    config.pCellStatPrms = &cell;
    config.nMaxCells = config.nMaxCellsPerSlot = config.nMaxTbs = 1;
    config.nMaxCbsPerTb = config.nMaxTotCbs = CB;
    config.nMaxRx = NR;
    config.nMaxPrb = RB;
#ifdef AERIAL_PUSCH_CPU_UCI
    auto sizes = Csi2Sizes;
    std::array<cuphyCsi2MapPrm_t, 2> maps{{{8, 0}, {2, 8}}};
    cuphyPuschCellStatPrm_t pusch_cell{};
    if (uci) {
        pusch_cell.nCsi2Maps = maps.size();
        pusch_cell.pCsi2MapBuffer = sizes.data();
        pusch_cell.pCsi2MapPrm = maps.data();
        cell.pPuschCellStatPrms = &pusch_cell;
        config.enableCsiP2Fapiv3 = 1;
        config.polarDcdrListSz = 1;
    }
#endif
    check(cuphyCreatePuschRx(&handles.rx, &config, nullptr), "CreatePuschRx");
}

void harq_replay(Handles &handles, const fs::path &assets, const fs::path &capture)
{
    constexpr unsigned process = 3, other_process = 4;
    const auto bad_slot = read<uint32_t>(capture / "slot.bin");
    const auto retry_slot = (bad_slot + 1) % 20;
    Slot first(capture, bad_slot, handles.iq);
    first.ue.harqProcessId = process;
    check(cuphySetupPuschRx(handles.rx, &first.params, nullptr), "HARQ first Setup");
    check(cuphyRunPuschRx(handles.rx, PUSCH_RUN_ALL_PHASES), "HARQ first Run");
    const auto expected = read<Payload>(capture / "payload.bin");
    const auto prior = read<std::array<uint8_t, A / 8 + 1>>(capture / "decoded-result.bin");
    if (!first.crc || prior[0] != 1 || !std::equal(first.payload.begin(), first.payload.end(), prior.begin() + 1))
        throw std::runtime_error("HARQ first transmission did not reproduce the recorded failure");
    std::printf("HARQ_FIRST slot=%u process=%u rv=0 crc=%u\n", bad_slot, process, first.crc);

    Buffers retry_vector{};
    if (!load_rx_assets(retry_vector, assets))
        throw std::runtime_error("Cannot load assets to generate retransmission IQ");
    retry_vector.payload = expected;
    transmit(retry_vector, 2, retry_slot);
    synthesize_pusch_iq(retry_vector);
    Slot retry(retry_vector.iq, retry_slot, handles.iq);
    retry.ue.ndi = 0;
    retry.ue.rv = 2;
    retry.ue.harqProcessId = other_process;
    if (cuphySetupPuschRx(handles.rx, &retry.params, nullptr) != CUPHY_STATUS_INVALID_ARGUMENT)
        throw std::runtime_error("HARQ accepted a retransmission on a different process");

    retry.ue.harqProcessId = process;
    check(cuphySetupPuschRx(handles.rx, &retry.params, nullptr), "HARQ RV2 Setup");
    check(cuphyRunPuschRx(handles.rx, PUSCH_RUN_FULL_SLOT_PROC), "HARQ RV2 Process");
    if (retry.crc != UINT32_MAX || retry.output.totNumPayloadBytes)
        throw std::runtime_error("PUSCH processing exposed results before Copy");
    check(cuphyRunPuschRx(handles.rx, PUSCH_RUN_FULL_SLOT_COPY), "HARQ RV2 Copy");
    const auto retry_errors = errors(retry.payload, expected);
    std::printf("HARQ_RETRY slot=%u process=%u rv=2 crc=%u payload_bit_errors=%u\n",
                retry_slot, process, retry.crc, retry_errors);
    if (retry.crc || retry_errors || retry.output.totNumPayloadBytes != retry.payload.size())
        throw std::runtime_error("HARQ combined result does not match the original TB");
    if (cuphySetupPuschRx(handles.rx, &retry.params, nullptr) != CUPHY_STATUS_INVALID_ARGUMENT)
        throw std::runtime_error("HARQ accepted stale retransmission state after CRC passed");
    std::puts("XSAI_CUPHY_HARQ_PASS independent_processes=1 released_after_crc_pass=1 phased_copy=1");
}
#ifdef AERIAL_PUSCH_CPU_UCI
void write_fapi_uci(const fs::path &path, unsigned slot, unsigned rnti,
                    const std::array<unsigned, 3> &length,
                    const std::array<uint8_t, 3> &status, const std::array<uint8_t, 3> &crc,
                    const cuphyUciOnPuschOutOffsets_t &offset, std::span<const uint8_t> bits)
{
    std::ofstream file(path, std::ios::binary);
    const auto put16 = [&](unsigned word) {
        file.put(char(word & 0xff));
        file.put(char(word >> 8));
    };
    put16(slot);
    put16(rnti);
    const std::array offsets{offset.harqPayloadByteOffset, offset.csi1PayloadByteOffset, offset.csi2PayloadByteOffset};
    const std::array crc_offsets{offset.harqCrcFlagOffset, offset.csi1CrcFlagOffset, offset.csi2CrcFlagOffset};
    for (unsigned i = 0; i < length.size(); ++i) {
        put16(length[i]);
        file.put(char(status[i]));
        file.put(char(length[i] > 11 ? crc.at(crc_offsets[i]) : 255));
        const unsigned bytes = (length[i] + 7) / 8;
        if (offsets[i] > bits.size() || bytes > bits.size() - offsets[i])
            throw std::runtime_error("Invalid cuPHY UCI payload offset");
        file.write(reinterpret_cast<const char *>(bits.data() + offsets[i]), bytes);
    }
    file.close();
    if (!file)
        throw std::runtime_error("Cannot write cuPHY UCI result");
}

void uci_replay(Handles &handles, char **begin, char **end, const fs::path &fapi_output = {})
{
    unsigned accepted = 0, rejected = 0;
    for (auto arg = begin; arg != end; ++arg) {
        const fs::path dir = *arg;
        std::array<uint32_t, 9> schedule{};
        std::array<uint32_t, 8> config;
        if (fapi_output.empty()) {
            schedule = read<decltype(schedule)>(dir / "schedule.bin");
            std::copy_n(schedule.begin(), config.size(), config.begin());
            config[3] = config[3] != 0;
        } else {
            config = read<decltype(config)>(dir / "uci-config.bin");
        }
        const auto [slot, ack, csi1, scheduled_csi2, alpha, b_ack, b_csi1, b_csi2] = config;
        if (slot >= 20 || ack > G || csi1 > G || scheduled_csi2 > 1 || alpha > 3
            || b_ack > 15 || b_csi1 > 18 || b_csi2 > 18)
            throw std::runtime_error("Invalid cuPHY UCI schedule");
        const auto options = dir / "uci-options.bin";
        const auto [has_data, reports] = fs::exists(options) ? read<std::array<uint32_t, 2>>(options)
            : std::array<uint32_t, 2>{1, scheduled_csi2};
        if (has_data > 1 || reports > 2 || (reports != 0) != (scheduled_csi2 != 0))
            throw std::runtime_error("Invalid advanced UCI schedule");
        Slot call(dir, slot, handles.iq);
        if (!has_data) {
            call.ue.pduBitmap = 0;
            call.ue.TBSize = 0;
            call.output.pTbCrcs = nullptr;
            call.output.pTbPayloads = nullptr;
        }
        cuphyUciOnPuschPrm_t uci{};
        uci.nBitsHarq = ack;
        uci.nBitsCsi1 = csi1;
        uci.alphaScaling = alpha;
        uci.betaOffsetHarqAck = b_ack;
        uci.betaOffsetCsi1 = b_csi1;
        uci.betaOffsetCsi2 = b_csi2;
        std::array<cuphyCalcCsi2SizePrm_t, 2> maps{};
        if (reports) {
            uci.nCsi2Reports = reports;
            auto &first = maps[0];
            first.nPart1Prms = 2;
            first.prmOffsets[0] = 1;
            first.prmSizes[0] = 2;
            first.prmOffsets[1] = 7;
            first.prmSizes[1] = 1;
            if (reports == 2) {
                maps[1].nPart1Prms = 1;
                maps[1].prmSizes[0] = 1;
                maps[1].csi2sizeMapIdx = 1;
            }
            uci.pCalcCsi2SizePrms = maps.data();
            call.ue.pduBitmap |= 32;
        }
        call.ue.pduBitmap |= 2;
        call.ue.pUciPrms = &uci;
        std::array<uint8_t, 3 * ((G + 31) / 32) * 4> bits{};
        std::array<uint8_t, 3> crc{255, 255, 255}, status{255, 255, 255};
        uint16_t csi2_size = UINT16_MAX;
        cuphyUciOnPuschOutOffsets_t offsets{};
        auto &out = call.output;
        out.pUciPayloads = bits.data();
        out.pUciCrcFlags = crc.data();
        out.pNumCsi2Bits = &csi2_size;
        out.pUciOnPuschOutOffsets = &offsets;
        out.HarqDetectionStatus = status.data();
        out.CsiP1DetectionStatus = status.data() + 1;
        out.CsiP2DetectionStatus = status.data() + 2;
        check(cuphySetupPuschRx(handles.rx, &call.params, nullptr), "UCI SetupPuschRx");
        check(cuphyRunPuschRx(handles.rx, PUSCH_RUN_FULL_SLOT_PROC), "UCI Process");
        if (out.totNumUciSegs || status[0] != 255 || call.crc != UINT32_MAX)
            throw std::runtime_error("PUSCH UCI was exposed before Copy");
        check(cuphyRunPuschRx(handles.rx, PUSCH_RUN_FULL_SLOT_COPY), "UCI Copy");

        if (!fapi_output.empty()) {
            write_fapi_uci(fapi_output / ("uci-" + std::to_string(arg - begin) + ".bin"), slot, call.ue.rnti,
                           {ack, csi1, csi2_size}, status, crc, offsets, bits);
            std::printf("XSAI_CUPHY_FAPI_UCI slot=%u harq_bits=%u csi1_bits=%u csi2_bits=%u "
                        "status=%u,%u,%u tb_crc=%u\n",
                        slot, ack, csi1, csi2_size, status[0], status[1], status[2], call.crc);
            continue;
        }
        const auto csi2 = schedule[3], bad = schedule[8];
        const auto expected_uci = read<std::array<uint32_t, 3>>(dir / "uci.bin");
        const auto word = [&](unsigned offset) {
            return uint32_t(bits.at(offset)) | (uint32_t(bits.at(offset + 1)) << 8)
                | (uint32_t(bits.at(offset + 2)) << 16) | (uint32_t(bits.at(offset + 3)) << 24);
        };
        const bool has_csi2 = csi2 && !bad;
        const auto tb_errors = has_data ? errors(call.payload, read<Payload>(dir / "payload.bin")) : 0;
        const auto ack_errors = std::popcount(word(offsets.harqPayloadByteOffset) ^ expected_uci[0]);
        const auto csi1_errors = std::popcount(word(offsets.csi1PayloadByteOffset) ^ expected_uci[1]);
        const auto csi2_errors = has_csi2 ? std::popcount(word(offsets.csi2PayloadByteOffset) ^ expected_uci[2]) : 0;
        std::printf("PUSCH_UCI case=%s slot=%u tb_crc=%u tb_bit_errors=%u ack_bit_errors=%d csi1_bit_errors=%d "
                    "csi2_bits=%u csi2_bit_errors=%d status_ack=%u status_csi1=%u status_csi2=%u segments=%u "
                    "reports=%u tbs=%u\n",
                    dir.filename().c_str(), slot, call.crc, tb_errors, ack_errors, csi1_errors, csi2_size, csi2_errors,
                    status[0], status[1], status[2], out.totNumUciSegs, reports, out.totNumTbs);
        if (ack_errors || out.totNumTbs != has_data
            || out.totNumPayloadBytes != (has_data ? call.payload.size() : 0)
            || (!bad && (csi1_errors || csi2_errors || (has_data && call.crc) || tb_errors))
            || (bad && has_data && (!call.crc || call.payload != Payload{}))
            || (!has_data && (call.crc != UINT32_MAX || call.payload != Payload{}))
            || csi2_size != (has_csi2 ? csi2 : 0) || out.totNumUciSegs != (has_csi2 ? 3 : 2)
            || status[0] != 5 || offsets.harqPayloadByteOffset != 0 || offsets.csi1PayloadByteOffset != 4
            || (has_csi2 && offsets.csi2PayloadByteOffset != 8)
            || status[1] != (csi1 <= 11 ? 5 : bad ? CUPHY_FAPI_CRC_FAILURE : CUPHY_FAPI_CRC_PASS)
            || (csi1 > 11 && crc.at(offsets.csi1CrcFlagOffset) != bad)
            || (has_csi2 && (status[2] != CUPHY_FAPI_CRC_PASS || crc.at(offsets.csi2CrcFlagOffset)))
            || (bad && status[2] != CUPHY_FAPI_CRC_FAILURE))
            throw std::runtime_error("PUSCH UCI CRC, payload, length or offset check failed");
        bad ? ++rejected : ++accepted;
    }
    if (!fapi_output.empty()) {
        std::printf("XSAI_CUPHY_FAPI_UCI_EXPORT_PASS samples=%td\n", end - begin);
        return;
    }
    std::printf("XSAI_CUPHY_PUSCH_UCI_PASS handles=1 crc_pass=%u csi1_crc_rejected=%u\n", accepted, rejected);
}
#endif
} // namespace

int xsai_pusch_rx_replay_main(int argc, char **argv)
{
    const bool harq = argc == 5 && std::string_view(argv[1]) == "--xsai-harq-replay";
    const bool decode = argc == 6 && std::string_view(argv[1]) == "--xsai-decode-iq";
#ifdef AERIAL_PUSCH_CPU_UCI
    const bool fapi_uci = argc >= 5 && std::string_view(argv[1]) == "--xsai-fapi-uci";
    const bool uci = fapi_uci || (argc >= 5 && std::string_view(argv[1]) == "--xsai-uci-replay");
#else
    const bool uci = false;
#endif
    if (!uci && !harq && !decode && (argc < 8 || (argc - 4) % 2 || std::string_view(argv[1]) != "--xsai-replay")) {
        std::fprintf(stderr, "Usage: %s --xsai-replay ASSETS OUTPUT_DIR CRC_STATUS CAPTURE_DIR [...]\n", argv[0]);
        std::fprintf(stderr, "       %s --xsai-harq-replay ASSETS OUTPUT_DIR BAD_CAPTURE\n", argv[0]);
        std::fprintf(stderr, "       %s --xsai-decode-iq ASSETS CAPTURE_DIR SLOT RESULT_FILE\n", argv[0]);
        return 2;
    }
    try {
        if (setenv("AERIAL_XSAI_PUSCH_ASSETS", argv[2], 1))
            throw std::runtime_error("Cannot configure asset path");
        Handles handles;
        create_handles(handles, uci);
#ifdef AERIAL_PUSCH_CPU_UCI
        if (uci) {
            uci_replay(handles, argv + 4, argv + argc, fapi_uci ? fs::path(argv[3]) : fs::path{});
            return 0;
        }
#endif
        if (harq) {
            harq_replay(handles, argv[2], argv[4]);
            return 0;
        }
        if (decode) {
            const fs::path capture = argv[3];
            const auto slot = read<uint32_t>(capture / "slot.bin");
            if (std::to_string(slot) != argv[4])
                throw std::runtime_error("Scheduled slot does not match the IQ capture");
            Slot call(capture, slot, handles.iq);
            check(cuphySetupPuschRx(handles.rx, &call.params, nullptr), "FAPI SetupPuschRx");
            check(cuphyRunPuschRx(handles.rx, PUSCH_RUN_ALL_PHASES), "FAPI RunPuschRx");
            if (call.output.totNumTbs != 1 || call.output.totNumPayloadBytes != call.payload.size())
                throw std::runtime_error("Unexpected TB size from PUSCH RX");
            std::ofstream out(argv[5], std::ios::binary);
            out.put(char(call.crc != 0));
            out.write(reinterpret_cast<const char *>(call.payload.data()), call.payload.size());
            out.close();
            if (!out)
                throw std::runtime_error("Cannot save FAPI decode result");
            std::printf("XSAI_CUPHY_FAPI_RX slot=%u crc_status=%u tb_bytes=%zu\n",
                        slot, unsigned(call.crc != 0), call.payload.size());
            return 0;
        }

        std::vector<uint32_t> slots;
        unsigned passed_crc = 0, failed_crc = 0;
        for (int i = 4; i < argc; i += 2) {
            const std::string_view expect = argv[i];
            if (expect != "0" && expect != "1")
                throw std::runtime_error("Expected CRC status must be 0 or 1");
            const bool expected_failure = expect == "1";
            const fs::path capture = argv[i + 1];
            const auto slot = read<uint32_t>(capture / "slot.bin");
            if (std::find(slots.begin(), slots.end(), slot) == slots.end())
                slots.push_back(slot);
            Slot call(capture, slot, handles.iq);
            check(cuphySetupPuschRx(handles.rx, &call.params, nullptr), "SetupPuschRx");
            check(cuphyRunPuschRx(handles.rx, PUSCH_RUN_ALL_PHASES), "RunPuschRx");
            if (cuphyRunPuschRx(handles.rx, PUSCH_RUN_ALL_PHASES) != CUPHY_STATUS_INVALID_ARGUMENT)
                throw std::runtime_error("A second Run without Setup reused a previous slot");

            // References are opened after decode and are only used by the verifier.
            const auto payload_errors = errors(call.payload, read<Payload>(capture / "payload.bin"));
            const auto cuda_errors = errors(call.payload, read<Payload>(capture / "cuda-payload.bin"));
            const auto cuda_crc = read<uint32_t>(capture / "cuda-crc.bin");
            const auto prior_file = capture / "decoded-result.bin";
            const bool has_prior = fs::exists(prior_file);
            unsigned prior_errors = 0;
            if (has_prior) {
                const auto prior = read<std::array<uint8_t, A / 8 + 1>>(prior_file);
                Payload prior_payload{};
                std::copy(prior.begin() + 1, prior.end(), prior_payload.begin());
                prior_errors = errors(call.payload, prior_payload) + (prior[0] != (call.crc != 0));
            }
            const unsigned index = (i - 4) / 2;
            std::printf("PUSCH_RX handle=%p invocation=%u slot=%u crc_status=%u crc_remainder=%u cuda_crc=%u "
                        "tb_bytes=%u payload_bit_errors=%u cuda_payload_bit_diff=%u prior_checked=%u prior_diff=%u\n",
                        static_cast<void *>(handles.rx), index, slot, unsigned(call.crc != 0), call.crc, cuda_crc,
                        call.output.totNumPayloadBytes, payload_errors, cuda_errors, unsigned(has_prior), prior_errors);
            if (call.output.totNumPayloadBytes != call.payload.size() || call.output.totNumTbs != 1
                || (call.crc != 0) != expected_failure || (cuda_crc != 0) != expected_failure
                || (!expected_failure && (payload_errors || cuda_errors))
                || (expected_failure && !has_prior) || prior_errors)
                throw std::runtime_error("CRC or decoded payload check failed at invocation " + std::to_string(index));
            std::ofstream out(fs::path(argv[3]) / ("tb-" + std::to_string(index) + ".bin"), std::ios::binary);
            out.write(reinterpret_cast<const char *>(call.payload.data()), call.payload.size());
            out.close();
            if (!out)
                throw std::runtime_error("Cannot save decoded payload");
            if (expected_failure)
                ++failed_crc;
            else
                ++passed_crc;
        }
        if (slots.size() < 2 || !passed_crc || !failed_crc)
            throw std::runtime_error("Replay must cover two distinct slots and both CRC outcomes");
        check(cuphyDestroyPuschRx(handles.rx), "DestroyPuschRx");
        handles.rx = nullptr;
        std::printf("XSAI_CUPHY_PUSCH_RX_PASS handles=1 distinct_slots=%zu crc_pass=%u crc_fail=%u\n",
                    slots.size(), passed_crc, failed_crc);
        return 0;
    } catch (const std::exception &error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
