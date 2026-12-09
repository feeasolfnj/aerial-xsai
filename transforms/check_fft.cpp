/* SPDX-License-Identifier: Apache-2.0 */
#include "fft.h"

#include <cstdio>
#include <numeric>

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
        if (!cases || cases > 256)
            throw std::runtime_error("Invalid number of transform cases");
        unsigned passed = 0;
        double worst = 0;
        for (unsigned index = 0; index < cases; ++index) {
            const auto header = file.read<uint32_t>(4);
            const unsigned op = header[0], n = header[1], mode_or_active = header[2], symbols = header[3];
            if (op > 4 || !n || n > 8192 || !symbols || symbols > 14)
                throw std::runtime_error("Invalid transform fixture header");
            double error;
            if (op == 4) {
                if (!mode_or_active || mode_or_active > n)
                    throw std::runtime_error("Invalid active subcarrier count");
                const auto prefix = file.read<uint32_t>(symbols);
                unsigned wave_count = symbols * n;
                for (unsigned length : prefix) {
                    if (length > n)
                        throw std::runtime_error("Invalid cyclic prefix");
                    wave_count += length;
                }
                const auto grid = file.read<IQ>(symbols * mode_or_active);
                const auto reference = file.read<IQ>(wave_count);
                const auto wave = aerial::ofdm_tx(grid, n, mode_or_active, prefix);
                const auto independent_rx = aerial::ofdm_rx(reference, n, mode_or_active, prefix);
                const auto roundtrip = aerial::ofdm_rx(wave, n, mode_or_active, prefix);
                const double tx_error = relative_error(wave, reference);
                const double rx_error = relative_error(independent_rx, grid);
                const double roundtrip_error = relative_error(roundtrip, grid);
                error = std::max({tx_error, rx_error, roundtrip_error});
                std::printf("OFDM fft=%u active=%u symbols=%u tx=%.3g rx=%.3g roundtrip=%.3g\n",
                            n, mode_or_active, symbols, tx_error, rx_error, roundtrip_error);
            } else {
                if (mode_or_active > 2 || symbols != 1)
                    throw std::runtime_error("Invalid transform normalization or batch");
                const auto input = file.read<IQ>(n);
                const auto reference = file.read<IQ>(n);
                const auto output = op < 2 ? aerial::fft(input, n, op & 1, aerial::Normalize(mode_or_active))
                                           : aerial::dft(input, op & 1);
                error = relative_error(output, reference);
                static const char *names[] = {"FFT", "IFFT", "DFT", "IDFT"};
                std::printf("%s n=%u norm=%u error=%.3g\n", names[op], n, mode_or_active, error);
            }
            worst = std::max(worst, error);
            passed += error <= 3e-6;
        }
        file.finish();
        std::printf("FFT_SUMMARY passed=%u cases=%u max_normalized_error=%.9g\n", passed, cases, worst);
        return passed == cases ? 0 : 1;
    } catch (const std::exception &error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 2;
    }
}
