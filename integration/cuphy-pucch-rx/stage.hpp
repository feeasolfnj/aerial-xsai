/* SPDX-License-Identifier: Apache-2.0 */
#pragma once

#include "launch.hpp"

inline void pucch_stage(unsigned stage, unsigned work, std::initializer_list<const void *> pointers,
                        std::initializer_list<unsigned> config, std::initializer_list<float> constants = {})
{
    control_stage(stage, work, pointers, config, constants);
}
