/* SPDX-License-Identifier: Apache-2.0 */
#pragma once

#include <array>

#ifndef AERIAL_PUSCH_FIRST_SYMBOL
#define AERIAL_PUSCH_FIRST_SYMBOL 2
#define AERIAL_PUSCH_SYMBOL_COUNT 12
#define AERIAL_PUSCH_DMRS_MASK 0x0004
#endif

namespace pusch_slot {
inline constexpr unsigned FirstSymbol = AERIAL_PUSCH_FIRST_SYMBOL;
inline constexpr unsigned Symbols = AERIAL_PUSCH_SYMBOL_COUNT;
inline constexpr unsigned DmrsMask = AERIAL_PUSCH_DMRS_MASK;
inline constexpr unsigned ActiveMask = ((1u << Symbols) - 1) << FirstSymbol;
inline constexpr unsigned DataMask = ActiveMask & ~DmrsMask;
static_assert(Symbols > 0 && FirstSymbol + Symbols <= 14 && DmrsMask
              && (DmrsMask & ActiveMask) == DmrsMask && DataMask);

constexpr unsigned count(unsigned mask)
{
    unsigned total = 0;
    for (; mask; mask >>= 1)
        total += mask & 1;
    return total;
}

template<unsigned Mask>
constexpr auto symbol_indices()
{
    std::array<unsigned, count(Mask)> result{};
    unsigned i = 0;
    for (unsigned symbol = 0; symbol < 14; ++symbol)
        if ((Mask >> symbol) & 1u)
            result[i++] = symbol;
    return result;
}

inline constexpr auto DmrsSymbols = symbol_indices<DmrsMask>();
inline constexpr auto DataSymbols = symbol_indices<DataMask>();

constexpr unsigned index_at(unsigned mask, unsigned symbol)
{
    return count(mask & ((1u << symbol) - 1));
}

constexpr unsigned closest_dmrs(unsigned symbol)
{
    unsigned best = 0, distance = 14;
    for (unsigned i = 0; i < DmrsSymbols.size(); ++i) {
        const unsigned pilot = DmrsSymbols[i];
        const unsigned separation = pilot > symbol ? pilot - symbol : symbol - pilot;
        if (separation < distance) {
            best = i;
            distance = separation;
        }
    }
    return best;
}
}
