/* SPDX-License-Identifier: Apache-2.0 */
#pragma once

#include "args.h"

#include <algorithm>
#include <initializer_list>
#include <stdexcept>

extern "C" int xsai_control_launch(unsigned stage, Arg *args, unsigned work, unsigned local_bytes);

inline void control_stage(unsigned stage, unsigned work, std::initializer_list<const void *> pointers,
                          std::initializer_list<unsigned> config, std::initializer_list<float> constants = {},
                          unsigned local_bytes = 0)
{
    Arg args{};
    std::transform(pointers.begin(), pointers.end(), args.p, [](const void *p) { return reinterpret_cast<uintptr_t>(p); });
    std::copy(config.begin(), config.end(), args.v);
    std::copy(constants.begin(), constants.end(), args.f);
    if (xsai_control_launch(stage, &args, work, local_bytes))
        throw std::runtime_error("Control-channel CPU stage failed");
}
