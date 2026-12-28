/* SPDX-License-Identifier: Apache-2.0 */
#pragma once

#include "link.hpp"

namespace aerial::offline::harq {
inline constexpr unsigned K1 = 5, Symbol = 13, Prb = 0, HoppingId = 41, InitialShift = 3;
enum class Feedback : uint8_t { ack = 0, nack = 1, dtx = 2 };
using UlIq = decltype(Buffers::iq);
struct Format0Grant {
    unsigned bwp_start, bwp_size, prb, second_prb, start_symbol, symbols;
    unsigned frequency_hop, group_hop, hopping_id, initial_shift;
};
std::vector<IQ> transmit(SlotId slot, Feedback feedback);
Feedback receive(SlotId slot, const UlIq &iq);
Feedback transceive_format0(SlotId slot, const Format0Grant &grant, Feedback feedback);
}
