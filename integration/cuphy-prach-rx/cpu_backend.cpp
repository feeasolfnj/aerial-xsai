/* SPDX-License-Identifier: Apache-2.0 */
#include <cuphy_api.h>

#include "../cuphy-cpu/tensor.hpp"
#include "launch.hpp"
#include "prach_tables.hpp"

#include <array>
#include <bit>
#include <cmath>
#include <complex>
#include <cstddef>
#include <cstring>
#include <memory>
#include <numbers>
#include <vector>

namespace {
constexpr unsigned Preambles = CUPHY_PRACH_RX_NUM_PREAMBLE;
constexpr unsigned MaxCells = 16, MaxOccasions = 64, MaxRx = 32;

struct Profile {
    unsigned length, fft, fronthaul, repetitions, ncs, kbar, spacing, antennas, root_index;
    float default_threshold;
};

cuphyStatus_t profiles(const cuphyPrachStatPrms_t *config, std::vector<Profile> &result)
{
    if (!config || !config->pCellPrms || !config->pOccaPrms || !config->nMaxCells || !config->nMaxOccaProc)
        return CUPHY_STATUS_INVALID_ARGUMENT;
    if (config->nMaxCells > MaxCells || config->nMaxOccaProc > MaxOccasions || config->enableUlRxBf
        || config->pOutInfo || (config->pDbg && (config->pDbg->pOutFileName || config->pDbg->enableApiLogging)))
        return CUPHY_STATUS_NOT_SUPPORTED;

    unsigned count = 0;
    for (unsigned i = 0; i < config->nMaxCells; ++i)
        count += config->pCellPrms[i].nFdmOccasions;
    if (!count || count > config->nMaxOccaProc)
        return CUPHY_STATUS_INVALID_ARGUMENT;
    result.resize(count);
    for (unsigned i = 0; i < config->nMaxCells; ++i) {
        const auto &c = config->pCellPrms[i];
        if (!c.nFdmOccasions || c.nFdmOccasions > 8 || c.occaStartIdx + c.nFdmOccasions > count
            || !c.N_ant || c.duplex > 1 || (c.FR != 1 && c.FR != 2))
            return CUPHY_STATUS_INVALID_ARGUMENT;
        if (c.N_ant > MaxRx || c.mu > 1 || c.restrictedSet)
            return CUPHY_STATUS_NOT_SUPPORTED;
        const auto *formats = c.FR == 2 ? prach_tables::FR2 : c.duplex ? prach_tables::FR1TDD : prach_tables::FR1FDD;
        const auto format = formats[c.configurationIndex];
        if (!format)
            return CUPHY_STATUS_NOT_SUPPORTED;
        const bool short_format = format == 2;
        const unsigned length = short_format ? 139 : 839;
        for (unsigned j = c.occaStartIdx; j < c.occaStartIdx + c.nFdmOccasions; ++j) {
            const auto &occasion = config->pOccaPrms[j];
            if (result[j].length || occasion.cellPrmStatIdx != i || occasion.prachRootSequenceIndex >= length - 1
                || occasion.prachZeroCorrConf >= 16)
                return CUPHY_STATUS_INVALID_ARGUMENT;
            const auto *shifts = short_format ? prach_tables::NCS_15kplus : prach_tables::NCS_1p25k;
            const unsigned ncs = shifts[occasion.prachZeroCorrConf];
            if (!ncs)
                return CUPHY_STATUS_NOT_SUPPORTED;
            const auto threshold = prach_tables::threshold[12 * c.mu + (short_format ? 0 : 6) + std::min(c.N_ant - 1, 5u)];
            result[j] = {length, short_format ? 256u : 1024u, short_format ? 144u : 864u,
                         short_format ? 12u : 1u, ncs, short_format ? 2u : c.mu ? 1u : 7u,
                         short_format ? 15000u << c.mu : 1250u, c.N_ant, occasion.prachRootSequenceIndex, threshold};
        }
    }
    return CUPHY_STATUS_SUCCESS;
}

float from_half(uint16_t x)
{
    const int exponent = (x >> 10) & 31;
    const auto fraction = x & 1023;
    const float magnitude = exponent ? std::ldexp(float(fraction + 1024), exponent - 25)
                                     : std::ldexp(float(fraction), -24);
    return x & 0x8000u ? -magnitude : magnitude;
}

float quantize_reference(double x)
{
    // The unit-amplitude reference lies in [-1, 1]. Round each component to FP16 before correlation.
    int exponent;
    std::frexp(x, &exponent);
    const int step = std::max(exponent - 11, -24);
    return float(std::ldexp(std::nearbyint(std::ldexp(x, -step)), step));
}

struct Occasion {
    Profile p;
    unsigned roots;
    std::vector<IQ> references, twiddles;

    explicit Occasion(Profile profile) : p(profile), roots((Preambles + zones() - 1) / zones()),
        references(roots * p.length), twiddles(p.fft / 2)
    {
        const auto *table = p.length == 139 ? prach_tables::logIdx2u_139 : prach_tables::logIdx2u_839;
        std::vector<std::complex<double>> base(p.length);
        for (unsigned row = 0; row < roots; ++row) {
            const auto u = table[(p.root_index + row) % (p.length - 1)];
            unsigned inverse = 1;
            while ((inverse * u) % p.length != 1)
                ++inverse;
            std::complex<double> sum{};
            for (unsigned k = 0; k < p.length; ++k) {
                const unsigned phase = u * (k * (k + 1) % (2 * p.length)) % (2 * p.length);
                base[k] = std::polar(1., -std::numbers::pi * phase / p.length);
                sum += base[k];
            }
            sum /= std::sqrt(double(p.length));
            for (unsigned k = 0; k < p.length; ++k) {
                const auto val = sum * std::conj(base[inverse * k % p.length]);
                references[row * p.length + k] = {quantize_reference(val.real()), quantize_reference(val.imag())};
            }
        }
        for (unsigned k = 0; k < twiddles.size(); ++k) {
            const double phase = 2 * std::numbers::pi * k / p.fft;
            twiddles[k] = {float(std::cos(phase)), float(std::sin(phase))};
        }
    }

    unsigned zones() const { return p.length / p.ncs; }
};

struct Request {
    unsigned static_index, output_index;
    float threshold;
    std::vector<IQ> iq;
};

template<class T>
auto values(const cuphyTensorPrm_t &tensor) { return static_cast<T *>(tensor.pAddr); }

float power_db(float power) { return power > 0 ? 10.f * std::log10(power) : -100.f; }

struct Detection {
    std::array<uint32_t, Preambles + 1> peaks;
    std::array<Pdp, Preambles> combined;
    std::array<float, MaxRx> antenna_rssi;
    std::array<float, 4> metrics;
};

Detection receive(const Occasion &o, const Request &q)
{
    const auto &p = o.p;
    const unsigned rows = p.antennas * o.roots;
    const unsigned log_fft = std::countr_zero(p.fft);
    std::vector<IQ> fft(rows * p.fft);
    std::vector<Pdp> pdp(p.antennas * Preambles);
    Detection d{};
    control_stage(2, rows * p.fft, {q.iq.data(), o.references.data(), fft.data()},
                {p.length, p.fft, p.fronthaul, p.antennas, o.roots, p.repetitions, 1, p.kbar, log_fft, p.ncs});
    control_stage(3, rows, {fft.data(), o.twiddles.data()}, {p.length, p.fft}, {}, p.fft * sizeof(IQ));
    control_stage(4, p.antennas * Preambles, {fft.data(), pdp.data()},
                {p.length, p.fft, p.fronthaul, p.antennas, o.roots, p.repetitions, 1, p.kbar, log_fft, p.ncs});
    control_stage(5, p.antennas, {q.iq.data(), d.antenna_rssi.data()},
                {p.length, p.fft, p.fronthaul, p.antennas, o.roots, p.repetitions});
    control_stage(6, 1, {pdp.data(), d.antenna_rssi.data(), d.combined.data(), d.peaks.data(), d.metrics.data()},
                {p.length, p.fft, p.fronthaul, p.antennas}, {q.threshold});
    return d;
}

bool output_tensors(const cuphyPrachDataOut_t &o, int slots)
{
    const void *addresses[]{o.numDetectedPrmb.pAddr, o.prmbIndexEstimates.pAddr, o.prmbDelayEstimates.pAddr,
                            o.prmbPowerEstimates.pAddr, o.rssi.pAddr, o.interference.pAddr, o.antRssi.pAddr};
    if (std::any_of(std::begin(addresses), std::end(addresses), [](const void *ptr) {
            return reinterpret_cast<uintptr_t>(ptr) % alignof(uint32_t) != 0;
        }))
        return false;
    return cpu_tensor(o.numDetectedPrmb, CUPHY_R_32U, {slots})
        && cpu_tensor(o.prmbIndexEstimates, CUPHY_R_32U, {Preambles, slots})
        && cpu_tensor(o.prmbDelayEstimates, CUPHY_R_32F, {Preambles, slots})
        && cpu_tensor(o.prmbPowerEstimates, CUPHY_R_32F, {Preambles, slots})
        && cpu_tensor(o.rssi, CUPHY_R_32F, {slots}) && cpu_tensor(o.interference, CUPHY_R_32F, {slots})
        && cpu_tensor(o.antRssi, CUPHY_R_32F, {MAX_N_ANTENNAS_SUPPORTED, slots});
}

void publish(const Profile &p, unsigned row, const Detection &d, const cuphyPrachDataOut_t &out)
{
    values<uint32_t>(out.numDetectedPrmb)[row] = d.peaks[0];
    const unsigned offset = row * Preambles;
    for (unsigned k = 0; k < d.peaks[0]; ++k) {
        const unsigned index = d.peaks[k + 1];
        const auto &peak = d.combined[index];
        values<uint32_t>(out.prmbIndexEstimates)[offset + k] = index;
        values<float>(out.prmbDelayEstimates)[offset + k] = std::max(peak.loc, 0) / float(p.fft * p.spacing);
        values<float>(out.prmbPowerEstimates)[offset + k] = peak.peak;
    }
    values<float>(out.rssi)[row] = power_db(d.metrics[0]);
    values<float>(out.interference)[row] = power_db(d.metrics[2]);
    for (unsigned r = 0; r < p.antennas; ++r)
        values<float>(out.antRssi)[row * MAX_N_ANTENNAS_SUPPORTED + r] = power_db(d.antenna_rssi[r]);
}
} // namespace

struct cuphyPrachRx {
    std::vector<Occasion> occasions;
    std::vector<Request> requests;
    cuphyPrachDataOut_t output{};
    unsigned capacity = 0;
};

cuphyStatus_t CUPHYWINAPI cuphyValidatePrachParams(const cuphyPrachStatPrms_t *params)
{
    try {
        std::vector<Profile> result;
        return profiles(params, result);
    } catch (const std::bad_alloc &) {
        return CUPHY_STATUS_ALLOC_FAILED;
    }
}

cuphyStatus_t CUPHYWINAPI cuphyCreatePrachRx(cuphyPrachRxHndl_t *handle, const cuphyPrachStatPrms_t *params)
{
    if (!handle)
        return CUPHY_STATUS_INVALID_ARGUMENT;
    *handle = nullptr;
    try {
        std::vector<Profile> result;
        if (const auto status = profiles(params, result); status != CUPHY_STATUS_SUCCESS)
            return status;
        auto instance = std::make_unique<cuphyPrachRx>();
        instance->capacity = params->nMaxOccaProc;
        for (auto profile : result)
            instance->occasions.emplace_back(profile);
        *handle = instance.release();
        return CUPHY_STATUS_SUCCESS;
    } catch (const std::bad_alloc &) {
        return CUPHY_STATUS_ALLOC_FAILED;
    }
}

cuphyStatus_t CUPHYWINAPI cuphySetupPrachRx(cuphyPrachRxHndl_t handle, cuphyPrachDynPrms_t *params)
{
    if (!handle)
        return CUPHY_STATUS_INVALID_ARGUMENT;
    handle->requests.clear();
    if (!params || !params->pOccaPrms || !params->pDataIn || !params->pDataIn->pTDataRx || !params->pDataOut
        || !params->nOccaProc || params->nOccaProc > handle->capacity)
        return CUPHY_STATUS_INVALID_ARGUMENT;
    if (params->cuStream || params->procModeBmsk != PRACH_PROC_MODE_NO_GRAPH || (params->pDbg && params->pDbg->enableApiLogging))
        return CUPHY_STATUS_NOT_SUPPORTED;
    if (!output_tensors(*params->pDataOut, params->nOccaProc) && !output_tensors(*params->pDataOut, handle->capacity))
        return CUPHY_STATUS_INVALID_ARGUMENT;
    std::array<bool, MaxOccasions> seen_static{}, seen_dynamic{};
    try {
        std::vector<Request> pending;
        for (unsigned j = 0; j < params->nOccaProc; ++j) {
            const auto &d = params->pOccaPrms[j];
            const unsigned s = d.occaPrmStatIdx, r = d.occaPrmDynIdx;
            if (s >= handle->occasions.size() || r >= params->nOccaProc || seen_static[s] || seen_dynamic[r]
                || !std::isfinite(d.force_thr0) || d.force_thr0 < 0)
                return CUPHY_STATUS_INVALID_ARGUMENT;
            seen_static[s] = seen_dynamic[r] = true;
            const auto &p = handle->occasions[s].p;
            const auto &grid = params->pDataIn->pTDataRx[r];
            if (d.nUplinkStreams && d.nUplinkStreams != p.antennas)
                return CUPHY_STATUS_NOT_SUPPORTED;
            if (!cpu_tensor(grid, CUPHY_C_16F, {int(p.fronthaul * p.repetitions), int(p.antennas)})
                && !cpu_iq_tensor(grid, CUPHY_C_16F, p.fronthaul, p.repetitions, p.antennas))
                return CUPHY_STATUS_INVALID_ARGUMENT;

            Request q{s, r, d.force_thr0 ? d.force_thr0 : p.default_threshold,
                      std::vector<IQ>(p.fronthaul * p.repetitions * p.antennas)};
            const auto *bytes = static_cast<const std::byte *>(grid.pAddr);
            for (size_t k = 0; k < q.iq.size(); ++k) {
                uint16_t sample[2];
                std::memcpy(sample, bytes + k * sizeof(sample), sizeof(sample));
                if ((sample[0] & 0x7c00u) == 0x7c00u || (sample[1] & 0x7c00u) == 0x7c00u)
                    return CUPHY_STATUS_INVALID_ARGUMENT;
                q.iq[k] = {from_half(sample[0]), from_half(sample[1])};
            }
            pending.push_back(std::move(q));
        }
        handle->requests = std::move(pending);
        handle->output = *params->pDataOut;
        if (params->pStatusOut)
            *params->pStatusOut = {CUPHY_PRACH_STATUS_SUCCESS_OR_UNTRACKED_ISSUE, UINT16_MAX, UINT16_MAX};
        return CUPHY_STATUS_SUCCESS;
    } catch (const std::bad_alloc &) {
        return CUPHY_STATUS_ALLOC_FAILED;
    }
}

cuphyStatus_t CUPHYWINAPI cuphyRunPrachRx(cuphyPrachRxHndl_t handle)
{
    if (!handle || handle->requests.empty())
        return CUPHY_STATUS_INVALID_ARGUMENT;
    const auto requests = std::move(handle->requests);
    handle->requests.clear();
    try {
        std::vector<Detection> results;
        for (const auto &q : requests)
            results.push_back(receive(handle->occasions[q.static_index], q));
        for (unsigned i = 0; i < requests.size(); ++i) {
            const auto &q = requests[i];
            publish(handle->occasions[q.static_index].p, q.output_index, results[i], handle->output);
        }
        return CUPHY_STATUS_SUCCESS;
    } catch (const std::bad_alloc &) {
        return CUPHY_STATUS_ALLOC_FAILED;
    } catch (const std::exception &) {
        return CUPHY_STATUS_INTERNAL_ERROR;
    }
}

cuphyStatus_t CUPHYWINAPI cuphyDestroyPrachRx(cuphyPrachRxHndl_t handle)
{
    if (!handle)
        return CUPHY_STATUS_INVALID_ARGUMENT;
    delete handle;
    return CUPHY_STATUS_SUCCESS;
}
