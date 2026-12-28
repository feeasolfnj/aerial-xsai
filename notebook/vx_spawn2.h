/* SPDX-License-Identifier: Apache-2.0
 * The Aerial-Vortex notebook kernels use these interfaces to address work
 * items. The CPU port executes one item at a time; a cooperative workgroup
 * has one participant that traverses its entire loop.
 */
#pragma once

#include <cstdint>

#define __kernel
#define __UNIFORM__

struct CpuIndex { unsigned x; };
inline constexpr CpuIndex threadIdx{0};
inline constexpr CpuIndex blockDim{1};

#ifdef AERIAL_CPU_STAGE_CONTEXT
namespace AERIAL_CPU_STAGE_CONTEXT {
#endif
extern CpuIndex blockIdx;
extern std::uint32_t cpu_local_words[];
#ifdef AERIAL_CPU_STAGE_CONTEXT
}
using AERIAL_CPU_STAGE_CONTEXT::blockIdx;
using AERIAL_CPU_STAGE_CONTEXT::cpu_local_words;
#endif

static inline std::uint32_t *__local_mem() { return cpu_local_words; }
inline void __syncthreads() {}
