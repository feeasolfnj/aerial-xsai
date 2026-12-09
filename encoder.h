/* SPDX-License-Identifier: Apache-2.0 */
#ifndef AERIAL_XSAI_ENCODER_H
#define AERIAL_XSAI_ENCODER_H

#include <stdint.h>

enum {
    LDPC_Z = 224, LDPC_WORDS = 7, LDPC_K = 22, LDPC_ROWS = 46,
    LDPC_N = 68, LDPC_EDGES = 316, LDPC_PUNCTURED_WORDS = (LDPC_N - 2) * LDPC_WORDS,
    DLSCH_PAYLOAD_BYTES = 1185, DLSCH_TB_BYTES = 1188,
    DLSCH_HALF_TB_BYTES = 594, DLSCH_CB_BYTES = 616,
    DLSCH_E = 7200, DLSCH_OUT_WORDS = 2 * DLSCH_E / 32,
};

struct ldpc_table {
    uint32_t row[LDPC_ROWS + 1];
    uint32_t col[LDPC_EDGES];
    uint32_t shift[LDPC_EDGES];
};

void aerial_ldpc_encode(const uint32_t *input, const struct ldpc_table *table,
                        uint32_t *codeword);
void aerial_prepare_tb(const uint8_t *payload, uint8_t *tb);
void aerial_append_tb_crc(uint8_t *tb);
void aerial_segment_tb(const uint8_t *tb, uint32_t cb[2][LDPC_K * LDPC_WORDS]);
void aerial_rate_match_cb(const uint32_t *punctured, uint32_t *interleaved);

#endif
