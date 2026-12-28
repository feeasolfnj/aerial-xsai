/* SPDX-License-Identifier: Apache-2.0 */
#pragma once

// 50 RB PDSCH from pdsch/tx.hpp and pdsch/prepare.py.
// Instantiate only the common rate recovery, min-sum and CRC stages.
constexpr unsigned QM = 4, G = 27600, RE = 6900, FILTER_IN = 4;
constexpr unsigned A = 14856, B = 14880, TBCRC = 24, CB = 2;
constexpr unsigned BG = 1, N = 68, M = 46, NNZ = 316, Z = 352, W = 11;
constexpr unsigned K = 7744, KP = 7464, DATA = 7440;
