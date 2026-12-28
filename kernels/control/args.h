/* SPDX-License-Identifier: Apache-2.0 */
#pragma once
#include <stdint.h>
#ifndef AERIAL_CONTROL_EXTERNAL_IQ
struct IQ {float r,i;};
#endif
struct Pdp {float mean,peak;int32_t loc;};
struct Arg {uint64_t p[8];uint32_t v[16];float f[4];};
