/* SPDX-License-Identifier: Apache-2.0 */
#include "notebook/vx_spawn2.h"

CpuIndex blockIdx;
alignas(16) std::uint32_t cpu_local_words[512];
