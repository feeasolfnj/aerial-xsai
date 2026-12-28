/* SPDX-License-Identifier: Apache-2.0 */
#pragma once
#include <stdint.h>

enum xsai_mac_op {
    XSAI_MAC_TICK = 1, XSAI_MAC_DL_SDU, XSAI_MAC_UL_CREDIT, XSAI_MAC_CRC,
    XSAI_MAC_UCI, XSAI_MAC_FINISH
};
enum { XSAI_MAC_DL_BYTES = 1857, XSAI_MAC_UL_BYTES = 24, XSAI_MAC_SDU_MAX = 1024 };

/* Local little-endian IPC between native OAI and the SCF adapter. */
/* UL_CREDIT packs LCID above the 8-bit grant count in value. */
struct xsai_mac_request {
    uint32_t op, frame, slot, value, length;
};
struct xsai_mac_slot {
    uint32_t has_dl, dl_harq, dl_rv, dl_ndi, dl_index, dl_k1;
    uint32_t has_grant, grant_harq, grant_ndi, grant_rv, grant_slot;
    uint32_t has_ul, ul_harq, ul_ndi, ul_rv, ul_handle;
    uint32_t has_pucch, pucch_handle, pucch_harq;
};

struct xsai_mac_ul_sdu {
    uint32_t lcid, length;
    uint8_t bytes[XSAI_MAC_UL_BYTES];
};
