/* SPDX-License-Identifier: Apache-2.0 */
#pragma once
#include <cuphy_api.h>

// Aerial 26-2 exposes F4 descriptors but omits the F4 pre-DFT OCC fields.
struct PucchF4Occ {
    unsigned length = 0;
    unsigned index = 0;

    bool valid() const { return (length == 2 || length == 4) && index < length; }
};

extern "C" cuphyStatus_t aerialXsaiSetPucchF4Occ(cuphyPucchRxHndl_t handle, unsigned length, unsigned index);
