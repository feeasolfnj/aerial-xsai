/* SPDX-License-Identifier: Apache-2.0
 * CPU integration of the Aerial-Vortex Type-1 DMRS and MMSE/LLR stages.
 */
#include "../phy_test.h"
#include "args.h"

#include <array>
#include <cstdio>
#include <initializer_list>

using Stage = void (*)(MimoArg &, unsigned);
#define DECLARE(n) void mimo_stage_##n(MimoArg &, unsigned);
DECLARE(0) DECLARE(1) DECLARE(2) DECLARE(3) DECLARE(4) DECLARE(5) DECLARE(6) DECLARE(7)
#undef DECLARE
static constexpr std::array<Stage, 8> stages = {mimo_stage_0, mimo_stage_1, mimo_stage_2, mimo_stage_3,
    mimo_stage_4, mimo_stage_5, mimo_stage_6, mimo_stage_7};

static bool check_case(Fixture &file)
{
    const auto shape = file.read<uint32_t>(9);
    const unsigned f = shape[0], layers = shape[1], rx_ports = shape[2], d = shape[3],
        qm = shape[4], observations = shape[5], interpolation = shape[7];
    const bool multiuser = shape[8];
    const float beta = file.read<float>(1)[0];
    if (!f || f > 3276 || f % 12 || !layers || layers > 4 || rx_ports < layers || rx_ports > 8 ||
        !d || d > 13 || qm < 2 || qm > 8 || qm % 2 || observations > 512 ||
        (multiuser && layers != 2) || !std::isfinite(beta) || beta <= 0 ||
        (interpolation && (interpolation != 4 && interpolation != 8)) ||
        interpolation * 12 > f)
        throw std::runtime_error("Invalid MIMO fixture parameters");

    const unsigned modulation_words = (d * f * qm * (multiuser ? 1 : layers) + 31) / 32;
    const auto bits = file.read<uint32_t>(modulation_words);
    const auto user1 = file.read<uint32_t>(multiuser ? modulation_words : 0);
    const auto pilot = file.read<IQ>(f / 2);
    const auto amp = file.read<float>(1u << (qm / 2));
    const auto truth = file.read<IQ>(f * rx_ports * layers);
    const auto noise = file.read<IQ>((d + 1) * f * rx_ports);
    const auto obs = file.read<IQ>(observations * rx_ports);
    const unsigned window = interpolation * 6;
    const auto wfreq = file.read<float>(3 * window * (window + 1));
    const auto shift = file.read<IQ>(window);
    const auto unshift = file.read<IQ>(window ? 2 * window + 1 : 0);

    std::vector<IQ> tx((d + 1) * f * layers), rx((d + 1) * f * rx_ports),
        ls(f / 4 * rx_ports * layers), est(f * rx_ports * layers), cov(rx_ports * rx_ports),
        inv(rx_ports * rx_ports), weights(f * layers * rx_ports), error_cov(f * layers * layers), symbols(d * f * layers);
    std::vector<float> gain(f * layers), prec(f * layers), llr(d * f * layers * qm),
        llr0(multiuser ? d * f * qm : 0), llr1(multiuser ? d * f * qm : 0);

    auto run = [&](unsigned stage, unsigned work, std::initializer_list<const void *> buffers,
                   float shrink = 0, float floor = 0, float scale = 0) {
        MimoArg arg{};
        std::copy(shape.begin(), shape.end(), arg.v);
        unsigned i = 0;
        for (const void *buffer : buffers)
            arg.p[i++] = reinterpret_cast<uintptr_t>(buffer);
        arg.f[0] = shrink;
        arg.f[1] = floor;
        arg.f[2] = scale;
        stages[stage](arg, work);
    };

    run(0, tx.size(), {bits.data(), pilot.data(), amp.data(), tx.data(), user1.data()}, 0, 0, beta);
    run(1, rx.size(), {tx.data(), truth.data(), noise.data(), rx.data()});
    run(2, ls.size(), {rx.data(), pilot.data(), ls.data()}, 0, 0, 1.f / beta);
    run(3, est.size(), {ls.data(), est.data(), rx.data(), pilot.data(), wfreq.data(), shift.data(), unshift.data()},
        0, 0, std::sqrt(2.0f) / beta);
    run(4, cov.size(), {rx.data(), obs.data(), cov.data(), ls.data(), pilot.data()}, .02f, 1e-5f, beta);
    run(5, 1, {cov.data(), inv.data()});
    run(6, f, {est.data(), inv.data(), weights.data(), gain.data(), prec.data(), error_cov.data()});
    run(7, symbols.size(), {rx.data(), weights.data(), prec.data(), amp.data(), symbols.data(), llr.data(),
                           llr0.data(), llr1.data()});

    double worst = 0;
    auto compare = [&]<class T>(const std::vector<T> &values) {
        worst = std::max(worst, relative_error(values, file.read<T>(values.size())));
    };
    compare(tx);
    compare(rx);
    compare(ls);
    compare(est);
    compare(cov);
    compare(inv);
    compare(weights);
    compare(gain);
    compare(prec);
    compare(error_cov);
    compare(symbols);
    auto reference = file.read<float>(llr.size());
    worst = std::max(worst, relative_error(llr, reference));
    unsigned sign_errors = 0, user_errors = 0;
    for (unsigned i = 0; i < llr.size(); ++i)
        sign_errors += (llr[i] < 0) != (reference[i] < 0);
    if (multiuser)
        for (unsigned word = 0; word < llr0.size(); ++word) {
            const unsigned tone = word / qm, bit = word % qm;
            user_errors += (llr0[word] != llr[(2 * tone) * qm + bit]) +
                           (llr1[word] != llr[(2 * tone + 1) * qm + bit]);
        }
    std::printf("MIMO rb=%u layers=%u rx=%u qm=%u wf=%u noise_obs=%u mu=%u max_normalized_error=%.9g llr_sign_errors=%u demux_errors=%u\n",
                f / 12, layers, rx_ports, qm, interpolation, observations, unsigned(multiuser),
                worst, sign_errors, user_errors);
    return worst <= 2e-4 && !sign_errors && !user_errors;
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        std::fprintf(stderr, "Usage: %s FIXTURE\n", argv[0]);
        return 2;
    }
    try {
        std::setvbuf(stdout, nullptr, _IOLBF, 0);
        Fixture file(argv[1]);
        const auto cases = file.read<uint32_t>(1)[0];
        if (!cases || cases > 64)
            throw std::runtime_error("Invalid case count");
        unsigned passed = 0;
        for (unsigned i = 0; i < cases; ++i)
            passed += check_case(file);
        file.finish();
        std::printf("MIMO_SUMMARY passed=%u cases=%u\n", passed, cases);
        return passed == cases ? 0 : 1;
    } catch (const std::exception &error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 2;
    }
}
