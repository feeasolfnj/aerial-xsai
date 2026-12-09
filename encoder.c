/* SPDX-License-Identifier: Apache-2.0
 * Adapted from NVIDIA Aerial cuPHY LDPC and downlink encoding
 * (Copyright 2025-2026 NVIDIA CORPORATION & AFFILIATES), and the local
 * Aerial-Vortex adaptations in aerial-ldpc/ldpc_port.cpp and full_stage.cpp.
 * BG1, Zc=224, Htype=3; DLSCH rate matching uses the fixed QPSK/RV0 fixture.
 */
#include "encoder.h"

#include <string.h>

static uint32_t rotate_word(const uint32_t *column, unsigned shift, unsigned word)
{
    const unsigned low = (word + shift / 32) % LDPC_WORDS;
    const unsigned high = (low + 1) % LDPC_WORDS;
    const unsigned bits = shift % 32;
    return bits ? (column[low] >> bits) | (column[high] << (32 - bits)) : column[low];
}

static void block_multiply(const struct ldpc_table *table, unsigned first_column,
                           unsigned last_column, unsigned first_row, uint32_t *words)
{
    for (unsigned row = first_row; row < LDPC_ROWS; ++row) {
        uint32_t *parity = words + (LDPC_K + row) * LDPC_WORDS;
        for (unsigned edge = table->row[row]; edge < table->row[row + 1]; ++edge) {
            const unsigned column = table->col[edge];
            if (column < first_column || column >= last_column)
                continue;
            const uint32_t *data = words + column * LDPC_WORDS;
            for (unsigned word = 0; word < LDPC_WORDS; ++word)
                parity[word] ^= rotate_word(data, table->shift[edge], word);
        }
    }
}

void aerial_ldpc_encode(const uint32_t *input, const struct ldpc_table *table,
                        uint32_t *codeword)
{
    memcpy(codeword, input, LDPC_K * LDPC_WORDS * sizeof(*input));
    uint32_t *parity = codeword + LDPC_K * LDPC_WORDS;
    memset(parity, 0, LDPC_ROWS * LDPC_WORDS * sizeof(*parity));
    block_multiply(table, 0, LDPC_K, 0, codeword);

    /* Compute the complete first parity column before rotating across words. */
    uint32_t first[LDPC_WORDS];
    memcpy(first, parity, sizeof(first));
    for (unsigned word = 0; word < LDPC_WORDS; ++word)
        parity[word] ^= parity[LDPC_WORDS + word] ^ parity[2 * LDPC_WORDS + word] ^
                        parity[3 * LDPC_WORDS + word];
    for (unsigned word = 0; word < LDPC_WORDS; ++word) {
        const uint32_t p1 = first[word] ^ rotate_word(parity, 1, word);
        const uint32_t p2 = parity[LDPC_WORDS + word] ^ parity[word] ^ p1;
        const uint32_t p3 = parity[2 * LDPC_WORDS + word] ^ p2;
        parity[LDPC_WORDS + word] = p1;
        parity[2 * LDPC_WORDS + word] = p2;
        parity[3 * LDPC_WORDS + word] = p3;
    }
    block_multiply(table, LDPC_K, LDPC_K + 4, 4, codeword);
}

static uint8_t reverse_byte(uint8_t x)
{
    x = ((x & 0x55u) << 1) | ((x >> 1) & 0x55u);
    x = ((x & 0x33u) << 2) | ((x >> 2) & 0x33u);
    return (uint8_t)((x << 4) | (x >> 4));
}

static void append_crc(uint8_t *bytes, unsigned length, uint32_t polynomial)
{
    uint32_t crc = 0;
    for (unsigned i = 0; i < length; ++i) {
        crc ^= (uint32_t)reverse_byte(bytes[i]) << 16;
        for (unsigned bit = 0; bit < 8; ++bit) {
            const uint32_t feedback = (crc & 0x800000u) ? polynomial : 0;
            crc = ((crc << 1) & 0xffffffu) ^ feedback;
        }
    }
    for (unsigned byte = 0; byte < 3; ++byte)
        bytes[length + byte] = reverse_byte((uint8_t)(crc >> (16 - 8 * byte)));
}

void aerial_prepare_tb(const uint8_t *payload, uint8_t *tb)
{
    for (unsigned i = 0; i < DLSCH_PAYLOAD_BYTES; ++i)
        tb[i] = reverse_byte(payload[i]);
    memset(tb + DLSCH_PAYLOAD_BYTES, 0, 3);
}

void aerial_append_tb_crc(uint8_t *tb)
{
    append_crc(tb, DLSCH_PAYLOAD_BYTES, 0x864cfbu);
}

void aerial_segment_tb(const uint8_t *tb, uint32_t cb[2][LDPC_K * LDPC_WORDS])
{
    for (unsigned i = 0; i < 2; ++i) {
        uint8_t *bytes = (uint8_t *)cb[i];
        memcpy(bytes, tb + i * DLSCH_HALF_TB_BYTES, DLSCH_HALF_TB_BYTES);
        append_crc(bytes, DLSCH_HALF_TB_BYTES, 0x800063u);
        memset(bytes + DLSCH_HALF_TB_BYTES + 3, 0, DLSCH_CB_BYTES - DLSCH_HALF_TB_BYTES - 3);
    }
}

static uint32_t extract16(const uint32_t *words, unsigned pos)
{
    const unsigned word = pos / 32, shift = pos % 32;
    uint32_t window = words[word] >> shift;
    if (shift > 16)
        window |= words[word + 1] << (32 - shift);
    return window & 0xffffu;
}

static uint32_t selected16(const uint32_t *words, unsigned pos)
{
    const unsigned filler_start = 4328, filler_length = 152;
    if (pos >= filler_start)
        return extract16(words, pos + filler_length);
    if (pos + 16 <= filler_start)
        return extract16(words, pos);
    const unsigned lower = filler_start - pos;
    return (extract16(words, pos) & ((1u << lower) - 1u)) |
           ((extract16(words, filler_start + filler_length) & ((1u << (16 - lower)) - 1u)) << lower);
}

static uint32_t spread16(uint32_t x)
{
    x = (x | (x << 8)) & 0x00ff00ffu;
    x = (x | (x << 4)) & 0x0f0f0f0fu;
    x = (x | (x << 2)) & 0x33333333u;
    return (x | (x << 1)) & 0x55555555u;
}

void aerial_rate_match_cb(const uint32_t *punctured, uint32_t *interleaved)
{
    for (unsigned i = 0; i < DLSCH_E / 32; ++i) {
        const unsigned pos = i * 16;
        interleaved[i] = spread16(selected16(punctured, pos)) |
                        (spread16(selected16(punctured, pos + DLSCH_E / 2)) << 1);
    }
}
