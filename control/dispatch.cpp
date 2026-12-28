/* SPDX-License-Identifier: Apache-2.0 */
#include "args.h"
#include "vx_spawn2.h"

#include <array>
#include <mutex>

namespace aerial_control_stage_context {
CpuIndex blockIdx;
// The 1024-point PRACH IFFT stores a complex FP32 row here.
alignas(16) std::uint32_t cpu_local_words[2048];
}

#define CONTROL_STAGES(M) \
    M(0) M(1) M(2) M(3) M(4) M(5) M(6) M(7) M(8) M(9) M(10) M(11) M(12) M(13) M(14) M(15) \
    M(16) M(17) M(18) M(19) M(20) M(21) M(22) M(23) M(24) M(25) M(26) M(27) M(28) M(29) M(30) M(31)
#define DECLARE(i) void control_stage_##i(Arg &, unsigned);
CONTROL_STAGES(DECLARE)
#undef DECLARE
#define STAGE_PTR(i) control_stage_##i,
static constexpr std::array stages{CONTROL_STAGES(STAGE_PTR)};
#undef STAGE_PTR
#undef CONTROL_STAGES

extern "C" int xsai_control_launch(unsigned stage, Arg *args, unsigned work, unsigned local_bytes)
{
    if (stage >= stages.size() || !args || !work || local_bytes > sizeof(cpu_local_words))
        return 1;
    static std::mutex launch_mutex;
    const std::lock_guard lock(launch_mutex);
    stages[stage](*args, work);
    return 0;
}
