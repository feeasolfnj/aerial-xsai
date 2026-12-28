/* SPDX-License-Identifier: Apache-2.0 */
#pragma once

#include <cuphy_api.h>
#include <span>
#include <vector>

// Encode the UCI.indication body for the OAI FAPI interface used by the replay.
// Returned bytes own their payload and do not depend on cuPHY output lifetimes.
std::vector<uint8_t> pack_oai_pucch_uci(uint16_t sfn, uint16_t slot,
                                      const cuphyPucchCellGrpDynPrm_t &pdus,
                                      std::span<const uint32_t> handles,
                                      const cuphyPucchDataOut_t &output,
                                      std::span<const uint8_t> payload);

void check_oai_pucch_uci(uint16_t slot, const cuphyPucchCellGrpDynPrm_t &pdus,
                         const cuphyPucchDataOut_t &output, std::span<const uint8_t> payload);
