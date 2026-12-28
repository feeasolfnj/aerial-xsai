/* SPDX-License-Identifier: Apache-2.0 */
#include <cuphy_api.h>

#include <array>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <initializer_list>
#include <stdexcept>
#include <string>
#include <vector>

#ifdef AERIAL_XSAI_OAI_RACH_CHECK
#include "../oai-fapi/prach_rach.hpp"
void check_oai_rach_indication(unsigned batch, std::span<const PrachRachOccasion> occasions);
#endif

namespace {
constexpr unsigned cells = 2, preambles = CUPHY_PRACH_RX_NUM_PREAMBLE;

template<class T>
void read(std::ifstream &stream, T &item)
{
    if (!stream.read(reinterpret_cast<char *>(&item), sizeof(item)))
        throw std::runtime_error("Truncated PRACH fixture");
}

void check(cuphyStatus_t status, const char *call)
{
    if (status != CUPHY_STATUS_SUCCESS)
        throw std::runtime_error(std::string(call) + " status=" + std::to_string(status));
}

struct Descriptors {
    std::vector<cuphyTensorDescriptor_t> all;
    ~Descriptors() { for (auto descriptor : all) cuphyDestroyTensorDescriptor(descriptor); }

    cuphyTensorPrm_t make(void *p, cuphyDataType_t type, std::initializer_list<int> dimensions)
    {
        cuphyTensorDescriptor_t d = nullptr;
        check(cuphyCreateTensorDescriptor(&d), "CreateTensorDescriptor");
        all.push_back(d);
        check(cuphySetTensorDescriptor(d, type, dimensions.size(), dimensions.begin(), nullptr, 0), "SetTensorDescriptor");
        return {d, p};
    }
};

struct Handle {
    cuphyPrachRxHndl_t v{};
    ~Handle() { if (v) cuphyDestroyPrachRx(v); }
};

struct RefPreamble { uint32_t id; float seconds, power; };

struct RefRequest {
    unsigned static_index, dynamic_index, count;
    float rssi, interference;
    std::array<float, 2> antennas;
    std::array<RefPreamble, preambles> results;
};

void close(float actual, float expected, float tolerance, const char *name)
{
    if (std::abs(actual - expected) > tolerance || !std::isfinite(actual))
        throw std::runtime_error(std::string(name) + " actual=" + std::to_string(actual) + " expected=" + std::to_string(expected));
}

void batch(std::ifstream &stream, cuphyPrachRxHndl_t h, const std::array<std::array<unsigned, 7>, cells> &profiles,
           unsigned invocation)
{
    unsigned used;
    read(stream, used);
    if (!used || used > cells)
        throw std::runtime_error("Invalid PRACH batch size");
    std::array<cuphyPrachOccaDynPrms_t, cells> requests{};
    std::array<cuphyTensorPrm_t, cells> sources{};
    std::array<RefRequest, cells> reference{};
    std::array<std::vector<uint16_t>, cells> iq;
    Descriptors descriptors;
    for (unsigned i = 0; i < used; ++i) {
        auto &r = reference[i];
        float forced;
        read(stream, r.static_index);
        read(stream, r.dynamic_index);
        read(stream, forced);
        read(stream, r.count);
        read(stream, r.rssi);
        read(stream, r.interference);
        read(stream, r.antennas);
        if (r.static_index >= cells || r.dynamic_index >= used || r.count > preambles)
            throw std::runtime_error("Invalid PRACH fixture index");
        for (unsigned j = 0; j < r.count; ++j)
            read(stream, r.results[j]);
        const auto &p = profiles[r.static_index];
        auto &samples = iq[r.dynamic_index];
        samples.resize(p[4] * p[5] * p[6] * 2);
        if (!stream.read(reinterpret_cast<char *>(samples.data()), samples.size() * sizeof(uint16_t)))
            throw std::runtime_error("Truncated PRACH IQ");
        requests[i] = {uint16_t(r.static_index), uint16_t(r.dynamic_index), forced, uint16_t(p[4])};
        auto &src = sources[r.dynamic_index];
        src = r.static_index == 0 ? descriptors.make(samples.data(), CUPHY_C_16F, {int(p[5]), int(p[6]), int(p[4])})
                                  : descriptors.make(samples.data(), CUPHY_C_16F, {int(p[5] * p[6]), int(p[4])});
    }
    std::array<uint32_t, cells> counts{UINT32_MAX, UINT32_MAX};
    std::array<uint32_t, preambles * cells> ids{};
    std::array<float, preambles * cells> power{}, delays{};
    std::array<float, cells> rssi{}, interference{};
    std::array<float, MAX_N_ANTENNAS_SUPPORTED * cells> antenna_rssi{};

    const int capacity = cells;
    cuphyPrachDataOut_t out{
        descriptors.make(counts.data(), CUPHY_R_32U, {capacity}),
        descriptors.make(ids.data(), CUPHY_R_32U, {preambles, capacity}),
        descriptors.make(delays.data(), CUPHY_R_32F, {preambles, capacity}),
        descriptors.make(power.data(), CUPHY_R_32F, {preambles, capacity}),
        descriptors.make(rssi.data(), CUPHY_R_32F, {capacity}),
        descriptors.make(antenna_rssi.data(), CUPHY_R_32F, {MAX_N_ANTENNAS_SUPPORTED, capacity}),
        descriptors.make(interference.data(), CUPHY_R_32F, {capacity})
    };
    cuphyPrachDataIn_t in{sources.data()};
    cuphyPrachStatusOut_t status{};
    cuphyPrachDynPrms_t params{};
    params.nOccaProc = used;
    params.pOccaPrms = requests.data();
    params.pDataIn = &in;
    params.pDataOut = &out;
    params.pStatusOut = &status;
    if (invocation == 0) {
        check(cuphySetupPrachRx(h, &params), "SetupPrachRx before invalid setup");
        const auto valid = requests[1].occaPrmDynIdx;
        requests[1].occaPrmDynIdx = requests[0].occaPrmDynIdx;
        if (cuphySetupPrachRx(h, &params) != CUPHY_STATUS_INVALID_ARGUMENT
            || cuphyRunPrachRx(h) != CUPHY_STATUS_INVALID_ARGUMENT)
            throw std::runtime_error("PRACH accepted duplicate output index or reused stale setup");
        requests[1].occaPrmDynIdx = valid;
    }
    check(cuphySetupPrachRx(h, &params), "SetupPrachRx");
    check(cuphyRunPrachRx(h), "RunPrachRx");
    if (cuphyRunPrachRx(h) != CUPHY_STATUS_INVALID_ARGUMENT || status.status != CUPHY_PRACH_STATUS_SUCCESS_OR_UNTRACKED_ISSUE)
        throw std::runtime_error("Incorrect PRACH lifecycle or status");
    for (unsigned i = 0; i < used; ++i) {
        const auto &r = reference[i];
        const unsigned row = r.dynamic_index;
        if (counts[row] != r.count)
            throw std::runtime_error("Unexpected PRACH detection count " + std::to_string(counts[row]));
        close(rssi[row], r.rssi, .01f, "RSSI dB");
        close(interference[row], r.interference, .05f, "Interference dB");
        for (unsigned k = 0; k < r.antennas.size(); ++k)
            close(antenna_rssi[row * MAX_N_ANTENNAS_SUPPORTED + k], r.antennas[k], .01f, "Antenna RSSI dB");
        std::printf("XSAI_PRACH_OCCASION batch=%u static=%u output=%u detected=%u", invocation, r.static_index, row, r.count);
        for (unsigned k = 0; k < r.count; ++k) {
            const unsigned index = row * preambles + k;
            if (ids[index] != r.results[k].id)
                throw std::runtime_error("Unexpected PRACH preamble identifier");
            close(delays[index], r.results[k].seconds, 1e-10f, "Delay seconds");
            close(power[index], r.results[k].power, 1e-4f, "Peak power");
            std::printf(" preamble=%u delay_us=%.4f", ids[index], delays[index] * 1e6);
        }
        std::putchar('\n');
    }
    if (used == 1 && counts[1] != UINT32_MAX)
        throw std::runtime_error("PRACH wrote to an unscheduled output index");
#ifdef AERIAL_XSAI_OAI_RACH_CHECK
    std::vector<PrachRachOccasion> fapi;
    for (unsigned i = 0; i < used; ++i) {
        const unsigned row = reference[i].dynamic_index;
        const unsigned count = counts[row];
        fapi.push_back({uint16_t(41 + reference[i].static_index), 2, uint8_t(i), rssi[row], 1.25f,
                        {ids.data() + row * preambles, count}, {delays.data() + row * preambles, count},
                        {power.data() + row * preambles, count}});
    }
    check_oai_rach_indication(invocation, fapi);
#endif
}
} // namespace

int main(int argc, char **argv)
{
    if (argc != 2)
        return 2;
    try {
        std::ifstream stream(argv[1], std::ios::binary);
        std::array<char, 8> magic;
        read(stream, magic);
        if (std::string(magic.data(), magic.size()) != "XSAIPRA1")
            throw std::runtime_error("Unexpected PRACH fixture header");
        std::array<cuphyPrachCellStatPrms_t, cells> config{};
        std::array<cuphyPrachOccaStatPrms_t, cells> occasions{};
        std::array<std::array<unsigned, 7>, cells> profiles;
        for (unsigned i = 0; i < cells; ++i) {
            auto &p = profiles[i];
            read(stream, p);
            config[i] = {uint8_t(i), 1, p[4], 1, 1, uint8_t(p[1]), uint8_t(p[0]), 0};
            occasions[i] = {uint16_t(i), uint16_t(p[3]), uint8_t(p[2])};
        }
        cuphyPrachStatPrms_t params{};
        params.nMaxCells = params.nMaxOccaProc = cells;
        params.pCellPrms = config.data();
        params.pOccaPrms = occasions.data();
        check(cuphyValidatePrachParams(&params), "ValidatePrachParams");
        config[0].restrictedSet = 1;
        if (cuphyValidatePrachParams(&params) != CUPHY_STATUS_NOT_SUPPORTED)
            throw std::runtime_error("PRACH accepted unsupported restricted-set configuration");
        config[0].restrictedSet = 0;
        Handle handle;
        check(cuphyCreatePrachRx(&handle.v, &params), "CreatePrachRx");
        unsigned runs;
        read(stream, runs);
        for (unsigned i = 0; i < runs; ++i)
            batch(stream, handle.v, profiles, i);
        if (stream.peek() != EOF)
            throw std::runtime_error("Trailing PRACH fixture bytes");
        std::printf("XSAI_CUPHY_PRACH_PASS handle=1 cells=%u batches=%u\n", cells, runs);
        return 0;
    } catch (const std::exception &e) {
        std::fprintf(stderr, "%s\n", e.what());
        return 1;
    }
}
