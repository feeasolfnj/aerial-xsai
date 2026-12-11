/* SPDX-License-Identifier: Apache-2.0 */
#include "encoder.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void read_exact(const char *dir, const char *name, void *target, size_t size)
{
    char path[1024];
    if (snprintf(path, sizeof(path), "%s/%s.bin", dir, name) >= (int)sizeof(path))
        exit(2);
    FILE *file = fopen(path, "rb");
    if (!file || fread(target, 1, size, file) != size || fgetc(file) != EOF) {
        fprintf(stderr, "Invalid fixture: %s (%zu expected bytes)\n", path, size);
        exit(2);
    }
    fclose(file);
}

static unsigned mismatches(const void *actual, const void *expected, size_t size)
{
    const uint8_t *a = actual, *b = expected;
    unsigned errors = 0;
    for (size_t i = 0; i < size; ++i)
        errors += (unsigned)__builtin_popcount((unsigned)(a[i] ^ b[i]));
    return errors;
}

static int valid_table(const struct ldpc_table *table)
{
    if (table->row[0] != 0 || table->row[LDPC_ROWS] != LDPC_EDGES)
        return 0;
    for (unsigned row = 0; row < LDPC_ROWS; ++row)
        if (table->row[row] > table->row[row + 1])
            return 0;
    for (unsigned edge = 0; edge < LDPC_EDGES; ++edge)
        if (table->col[edge] >= LDPC_N || table->shift[edge] >= LDPC_Z)
            return 0;
    return 1;
}

static unsigned syndrome_errors(const struct ldpc_table *table, const uint32_t *words)
{
    unsigned errors = 0;
    uint8_t bits[LDPC_N][2 * LDPC_Z];
    for (unsigned col = 0; col < LDPC_N; ++col) {
        for (unsigned pos = 0; pos < LDPC_Z; ++pos)
            bits[col][pos] = (words[col * LDPC_WORDS + pos / 32] >> (pos % 32)) & 1u;
        memcpy(bits[col] + LDPC_Z, bits[col], LDPC_Z);
    }
    for (unsigned row = 0; row < LDPC_ROWS; ++row) {
        uint8_t sums[LDPC_Z] = {0};
        for (unsigned edge = table->row[row]; edge < table->row[row + 1]; ++edge) {
            const uint8_t *shifted = bits[table->col[edge]] + table->shift[edge];
            for (unsigned pos = 0; pos < LDPC_Z; ++pos)
                sums[pos] ^= shifted[pos];
        }
        for (unsigned pos = 0; pos < LDPC_Z; ++pos)
            errors += sums[pos];
    }
    return errors;
}

static uint64_t cycles(void)
{
#if defined(__riscv)
    uint64_t count;
    __asm__ volatile ("rdcycle %0" : "=r"(count) :: "memory");
    return count;
#else
    return 0;
#endif
}

static unsigned ldpc_check(const char *dir, const struct ldpc_table *table)
{
    enum { CASES = 17 };
    uint32_t input[CASES][LDPC_K * LDPC_WORDS];
    uint32_t reference[CASES][LDPC_N * LDPC_WORDS];
    uint32_t code[LDPC_N * LDPC_WORDS];
    unsigned errors = 0, syndrome = 0;
    uint64_t enc_cycles = 0;
    read_exact(dir, "input", input, sizeof(input));
    read_exact(dir, "reference", reference, sizeof(reference));
    for (unsigned n = 0; n < CASES; ++n) {
        const uint64_t begin = cycles();
        aerial_ldpc_encode(input[n], table, code);
        enc_cycles += cycles() - begin;
        errors += mismatches(code, reference[n], sizeof(code));
        syndrome += syndrome_errors(table, code);
    }
    printf("LDPC cases=%u compared_bits=%u bit_errors=%u syndrome_violations=%u cycles_total=%" PRIu64 "\n",
           CASES, CASES * LDPC_N * LDPC_Z, errors, syndrome, enc_cycles);
    return errors + syndrome;
}

static unsigned dlsch_check(const char *dir, const struct ldpc_table *table, int full_codeword)
{
    unsigned errors[6];
    uint64_t elapsed[6];
    uint8_t raw[DLSCH_TB_BYTES], tb[DLSCH_TB_BYTES];
    uint32_t cb[2][LDPC_K * LDPC_WORDS];
    uint32_t code[2][LDPC_N * LDPC_WORDS], final[DLSCH_OUT_WORDS];
    uint32_t punctured[2][LDPC_PUNCTURED_WORDS];
    uint8_t rate[2 * DLSCH_E / 8];
    uint8_t reference[sizeof(code)];
    read_exact(dir, "raw", raw, sizeof(raw));

    elapsed[0] = cycles();
    aerial_prepare_tb(raw, tb);
    elapsed[1] = cycles();
    read_exact(dir, "prepared", reference, sizeof(tb));
    errors[0] = mismatches(tb, reference, sizeof(tb));

    const uint64_t crc_start = cycles();
    aerial_append_tb_crc(tb);
    elapsed[2] = cycles() - crc_start;
    read_exact(dir, "tb", reference, sizeof(tb));
    errors[1] = mismatches(tb, reference, sizeof(tb));

    const uint64_t cb_start = cycles();
    aerial_segment_tb(tb, cb);
    elapsed[3] = cycles() - cb_start;
    read_exact(dir, "cb", reference, sizeof(cb));
    errors[2] = mismatches(cb, reference, sizeof(cb));

    const uint64_t ldpc_start = cycles();
    for (unsigned i = 0; i < 2; ++i) {
        aerial_ldpc_encode(cb[i], table, code[i]);
        memcpy(punctured[i], code[i] + 2 * LDPC_WORDS, sizeof(punctured[i]));
    }
    elapsed[4] = cycles() - ldpc_start;
    read_exact(dir, "ldpc", reference, sizeof(punctured));
    errors[3] = mismatches(punctured, reference, sizeof(punctured));
    unsigned full_codeword_errors = 0;
    if (full_codeword) {
        read_exact(dir, "code", reference, sizeof(code));
        full_codeword_errors = mismatches(code, reference, sizeof(code));
        printf("DLSCH_FULL_CODEWORD compared_bits=%zu bit_errors=%u\n", sizeof(code) * 8, full_codeword_errors);
    }

    const uint64_t rm_start = cycles();
    for (unsigned i = 0; i < 2; ++i)
        aerial_rate_match_cb(punctured[i], final + i * DLSCH_E / 32);
    elapsed[5] = cycles() - rm_start;
    read_exact(dir, "final", reference, sizeof(final));
    errors[5] = mismatches(final, reference, sizeof(final));

    read_exact(dir, "rate", rate, sizeof(rate));
    errors[4] = 0;
    for (unsigned i = 0; i < 2; ++i) {
        for (unsigned bit = 0; bit < DLSCH_E; ++bit) {
            const unsigned src = i * DLSCH_E + bit;
            const unsigned dst = i * DLSCH_E + 2 * (bit % (DLSCH_E / 2)) + bit / (DLSCH_E / 2);
            errors[4] += ((rate[src / 8] >> (src % 8)) ^ (final[dst / 32] >> (dst % 32))) & 1u;
        }
    }
    const unsigned syndrome = syndrome_errors(table, code[0]) + syndrome_errors(table, code[1]);
    printf("DLSCH prepared_errors=%u tb_errors=%u cb_errors=%u ldpc_errors=%u rate_errors=%u final_errors=%u syndrome_violations=%u\n",
           errors[0], errors[1], errors[2], errors[3], errors[4], errors[5], syndrome);
    printf("DLSCH_CYCLES prepare=%" PRIu64 " tb_crc=%" PRIu64 " segmentation=%" PRIu64
           " ldpc=%" PRIu64 " rate_match=%" PRIu64 "\n",
           elapsed[1] - elapsed[0], elapsed[2], elapsed[3], elapsed[4], elapsed[5]);
    return errors[0] + errors[1] + errors[2] + errors[3] + errors[4] + errors[5] + syndrome + full_codeword_errors;
}

int main(int argc, char **argv)
{
    if (argc != 4 || (strcmp(argv[1], "ldpc") && strcmp(argv[1], "dlsch") && strcmp(argv[1], "dlsch-full"))) {
        fprintf(stderr, "Usage: %s ldpc|dlsch|dlsch-full TABLE_DIR INPUT_DIR\n", argv[0]);
        return 2;
    }
    struct ldpc_table table;
    read_exact(argv[2], "table", &table, sizeof(table));
    if (!valid_table(&table)) {
        fputs("Invalid LDPC sparse graph\n", stderr);
        return 2;
    }
    const unsigned errors = strcmp(argv[1], "ldpc") ? dlsch_check(argv[3], &table, !strcmp(argv[1], "dlsch-full"))
                                                   : ldpc_check(argv[3], &table);
    puts(errors ? "FAILED" : "PASSED");
    return errors != 0;
}
