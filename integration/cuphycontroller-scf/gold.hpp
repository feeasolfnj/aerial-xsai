/* SPDX-License-Identifier: Apache-2.0 */
#pragma once

#include <cstdint>

namespace aerial::offline {
class Gold {
public:
    explicit Gold(uint32_t seed) : x2_(seed)
    {
        for (unsigned i = 0; i < 1600; ++i)
            next();
    }
    unsigned next()
    {
        const unsigned out = (x1_ ^ x2_) & 1u;
        x1_ = (x1_ >> 1) | (((x1_ ^ (x1_ >> 3)) & 1u) << 30);
        x2_ = (x2_ >> 1) | (((x2_ ^ (x2_ >> 1) ^ (x2_ >> 2) ^ (x2_ >> 3)) & 1u) << 30);
        return out;
    }
private:
    uint32_t x1_ = 1, x2_;
};
} // namespace aerial::offline
