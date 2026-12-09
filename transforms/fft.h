/* SPDX-License-Identifier: Apache-2.0 */
#pragma once

#include "../phy_test.h"

namespace aerial {

enum class Normalize { None, Backward, Unitary };

std::vector<IQ> fft(const std::vector<IQ> &input, unsigned n, bool inverse, Normalize norm);
std::vector<IQ> dft(const std::vector<IQ> &input, bool inverse);
std::vector<IQ> ofdm_tx(const std::vector<IQ> &grid, unsigned n, unsigned active,
                        const std::vector<uint32_t> &prefix);
std::vector<IQ> ofdm_rx(const std::vector<IQ> &wave, unsigned n, unsigned active,
                        const std::vector<uint32_t> &prefix);

}
