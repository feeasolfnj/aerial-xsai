/* OAI Public License 1.1. INT16 16-QAM formulation from the XSAI-aligned
 * Aerial-Vortex benchmark, with interleaved IQ and magnitude inputs.
 */
#include <cstdint>

void llr16qam(const std::int16_t *iq, const std::int16_t *magnitude,
             std::int16_t *output, unsigned positions)
{
    for (unsigned i = 0; i < positions; ++i) {
        const int real = iq[2 * i];
        const int imag = iq[2 * i + 1];
        output[4 * i] = real;
        output[4 * i + 1] = imag;
        output[4 * i + 2] = magnitude[2 * i] - (real < 0 ? -real : real);
        output[4 * i + 3] = magnitude[2 * i + 1] - (imag < 0 ? -imag : imag);
    }
}
