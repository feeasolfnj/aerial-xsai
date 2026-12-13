/* SPDX-License-Identifier: Apache-2.0 */
#include <gem5/asm/generic/m5ops.h>
.text
.globl m5_exit
m5_exit:
    .long 0x0000007b | (M5OP_EXIT << 25)
    ret
