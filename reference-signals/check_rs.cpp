/* SPDX-License-Identifier: Apache-2.0
 * Direct CPU dispatch for the Aerial-Vortex CSI-RS and SRS algorithms.
 */
#include "args.h"
#define AERIAL_PHY_EXTERNAL_IQ
#include "../phy_test.h"

#include <array>
#include <cstdio>
#include <initializer_list>

using Stage = void (*)(arg_t &, unsigned);
#define DECLARE(n) void rs_stage_##n(arg_t &, unsigned);
DECLARE(0) DECLARE(1) DECLARE(2) DECLARE(3) DECLARE(4)
DECLARE(5) DECLARE(6) DECLARE(7) DECLARE(8) DECLARE(9)
#undef DECLARE
static constexpr std::array<Stage, 10> stages = {rs_stage_0, rs_stage_1, rs_stage_2, rs_stage_3, rs_stage_4,
    rs_stage_5, rs_stage_6, rs_stage_7, rs_stage_8, rs_stage_9};

static void call(unsigned stage, unsigned work, arg_t &args, std::initializer_list<const void *> buffers)
{
    unsigned i = 0;
    for (const void *buffer : buffers)
        args.p[i++] = reinterpret_cast<uintptr_t>(buffer);
    stages[stage](args, work);
}

static bool csi(Fixture &file)
{
    const auto shape = file.read<uint32_t>(8);
    const unsigned row = shape[0];
    arg_t a{};
    a.nsc = shape[1]; a.nant = shape[2]; a.rows_out = shape[3]; a.ports = shape[4];
    a.n = shape[5]; a.slot = shape[6]; a.identity = shape[7]; a.beta = file.read<float>(1)[0];
    if (!row || row > 18 || a.nsc != 144 || a.nant != 2 || !a.rows_out || a.rows_out > 12 ||
        !a.ports || a.ports > 32 || a.n != a.ports * a.rows_out || !std::isfinite(a.beta) || a.beta <= 0)
        throw std::runtime_error("Invalid CSI-RS geometry");
    const auto lut = file.read<uint32_t>(52 * 2);
    const auto plans = file.read<PilotPlan>(a.n);
    const unsigned plane = 14 * a.nsc;
    std::vector<bool> observed(plane);
    for (const auto &plan : plans) {
        if (plan.port >= a.ports || plan.out_rb >= a.rows_out || !plan.count || plan.count > 8)
            throw std::runtime_error("Invalid CSI-RS plan");
        for (unsigned i = 0; i < plan.count; ++i) {
            if (plan.t[i].sc >= a.nsc || plan.t[i].sym >= 14 || plan.t[i].m >= 52 * 16 ||
                (plan.t[i].sign != 1 && plan.t[i].sign != -1))
                throw std::runtime_error("Invalid CSI-RS pilot term");
            observed[plan.t[i].sym * a.nsc + plan.t[i].sc] = true;
        }
    }
    const auto h = file.read<IQ>(a.nant * a.ports);
    std::vector<uint32_t> gold(14 * 52);
    std::vector<IQ> tx(a.ports * plane), rx(a.nant * plane), estimate(a.nant * a.ports * a.rows_out);
    for (unsigned p = 0; p < a.ports; ++p)
        tx[(p + 1) * plane - 1] = {.17f, -.04f};
    call(0, gold.size(), a, {lut.data(), gold.data()});
    call(1, a.n, a, {plans.data(), gold.data(), tx.data()});
    // The estimator reads only the pilot REs; other received samples can stay zero.
    for (unsigned j = 0; j < plane; ++j) {
        if (!observed[j])
            continue;
        for (unsigned r = 0; r < a.nant; ++r) {
            for (unsigned p = 0; p < a.ports; ++p) {
                const IQ g = h[r * a.ports + p];
                const IQ x = tx[p * plane + j];
                IQ &y = rx[r * plane + j];
                y.r += x.r * g.r - x.i * g.i;
                y.i += x.r * g.i + x.i * g.r;
            }
        }
    }
    call(2, a.n * a.nant, a, {plans.data(), gold.data(), rx.data(), estimate.data()});
    const double tx_error = relative_error(tx, file.read<IQ>(tx.size()));
    const double est_error = relative_error(estimate, file.read<IQ>(estimate.size()));
    std::printf("CSI_RS row=%u ports=%u rx=%u tx_error=%.9g channel_error=%.9g\n",
                row, a.ports, a.nant, tx_error, est_error);
    return tx_error <= 1e-6 && est_error <= 2e-5;
}

static bool srs(Fixture &file)
{
    constexpr unsigned pilots = 1632, block = 24, blocks = pilots / block, groups = pilots / 12;
    const auto shape = file.read<uint32_t>(6);
    arg_t a{};
    a.nsc = shape[0]; a.nant = shape[1]; a.prime = shape[2]; a.root = shape[3];
    a.symbol = shape[4]; a.comb_offset = shape[5];
    if (a.nsc != pilots * 2 || !a.nant || a.nant > 4 || a.prime != 1627 || !a.root || a.root >= a.prime ||
        a.symbol >= 14 || a.comb_offset >= 2)
        throw std::runtime_error("Invalid SRS geometry");
    const auto wide_filter = file.read<IQ>(block * block);
    const auto narrow_filter = file.read<IQ>(block * block);
    const auto iq = file.read<IQ>(a.nant * a.nsc);
    std::vector<IQ> sequence(pilots), grid(14 * a.nsc), removed(a.nant * pilots), wide(removed.size()),
        corr(blocks), rotation(pilots), narrow(removed.size()), estimate(a.nant * groups), energy(estimate.size());
    call(3, (pilots + 7) / 8, a, {sequence.data()});
    call(4, pilots, a, {sequence.data(), grid.data()});
    call(5, removed.size(), a, {sequence.data(), iq.data(), removed.data()});
    call(6, wide.size(), a, {removed.data(), wide_filter.data(), wide.data()});
    call(7, blocks, a, {wide.data(), corr.data(), rotation.data()});
    call(8, narrow.size(), a, {removed.data(), narrow_filter.data(), rotation.data(), narrow.data()});
    call(9, estimate.size(), a, {removed.data(), narrow.data(), rotation.data(), estimate.data(), energy.data()});
    const double tx_error = relative_error(grid, file.read<IQ>(grid.size()));
    const double corr_error = relative_error(corr, file.read<IQ>(corr.size()));
    const double est_error = relative_error(estimate, file.read<IQ>(estimate.size()));
    const double energy_error = relative_error(energy, file.read<IQ>(energy.size()));
    std::printf("SRS rb=272 rx=%u tx_error=%.9g delay_corr_error=%.9g channel_error=%.9g energy_error=%.9g\n",
                a.nant, tx_error, corr_error, est_error, energy_error);
    return std::max({tx_error, corr_error, est_error, energy_error}) <= 6e-4;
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
        if (!cases || cases > 19)
            throw std::runtime_error("Invalid reference-signal case count");
        unsigned passed = 0;
        for (unsigned i = 0; i < cases; ++i) {
            const unsigned op = file.read<uint32_t>(1)[0];
            if (op > 1)
                throw std::runtime_error("Invalid reference-signal opcode");
            passed += op ? srs(file) : csi(file);
        }
        file.finish();
        std::printf("RS_SUMMARY passed=%u cases=%u\n", passed, cases);
        return passed == cases ? 0 : 1;
    } catch (const std::exception &error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 2;
    }
}
