/* SPDX-License-Identifier: Apache-2.0 */
#define CONCAT_IMPL(a, b) a##b
#define CONCAT(a, b) CONCAT_IMPL(a, b)
#ifndef AERIAL_STAGE_ARG
#define AERIAL_STAGE_ARG arg_t
#endif
#ifndef AERIAL_STAGE_PREFIX
#define AERIAL_STAGE_PREFIX stage_
#endif
#define kernel_main CONCAT(AERIAL_STAGE_PREFIX, CONCAT(kernel_, STAGE))
#include "kernel.cpp"

void CONCAT(AERIAL_STAGE_PREFIX, STAGE)(AERIAL_STAGE_ARG &args, unsigned work_items)
{
    for (unsigned i = 0; i < work_items; ++i) {
        blockIdx.x = i;
        kernel_main(&args);
    }
}
