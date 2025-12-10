/*
 * CMAP - Bitset operations
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cmap/cmap.h"

/* External SIMD functions */
extern void cmap_bitset_and_simd(uint64_t *dst, const uint64_t *src, size_t num_words);
extern void cmap_bitset_or_simd(uint64_t *dst, const uint64_t *src, size_t num_words);
extern size_t cmap_bitset_popcount_simd(const uint64_t *bits, size_t num_words);

/*
 * Allocate a bitset
 */
cmap_error_t cmap_bitset_alloc(cmap_bitset_t *bs, size_t num_bits)
{
    if (!bs) {
        return CMAP_ERR_NULL_PTR;
    }

    if (num_bits == 0) {
        return CMAP_ERR_INVALID_ARG;
    }

    bs->num_bits = num_bits;
    bs->num_words = (num_bits + 63) / 64;
    bs->bits = calloc(bs->num_words, sizeof(uint64_t));

    if (!bs->bits) {
        return CMAP_ERR_OUT_OF_MEMORY;
    }

    bs->num_set = 0;
    bs->count_valid = true;

    return CMAP_OK;
}

/*
 * Free a bitset
 */
void cmap_bitset_free(cmap_bitset_t *bs)
{
    if (!bs) return;

    free(bs->bits);
    memset(bs, 0, sizeof(*bs));
}

/*
 * Clear all bits
 */
void cmap_bitset_clear(cmap_bitset_t *bs)
{
    if (!bs || !bs->bits) return;

    memset(bs->bits, 0, bs->num_words * sizeof(uint64_t));
    bs->num_set = 0;
    bs->count_valid = true;
}

/*
 * Set a bit
 */
void cmap_bitset_set(cmap_bitset_t *bs, size_t idx)
{
    if (!bs || !bs->bits || idx >= bs->num_bits) return;

    size_t word = idx / 64;
    size_t bit = idx % 64;

    if (!(bs->bits[word] & (1ULL << bit))) {
        bs->bits[word] |= (1ULL << bit);
        if (bs->count_valid) {
            bs->num_set++;
        }
    }
}

/*
 * Clear a bit
 */
void cmap_bitset_unset(cmap_bitset_t *bs, size_t idx)
{
    if (!bs || !bs->bits || idx >= bs->num_bits) return;

    size_t word = idx / 64;
    size_t bit = idx % 64;

    if (bs->bits[word] & (1ULL << bit)) {
        bs->bits[word] &= ~(1ULL << bit);
        if (bs->count_valid) {
            bs->num_set--;
        }
    }
}

/*
 * Test a bit
 */
bool cmap_bitset_test(const cmap_bitset_t *bs, size_t idx)
{
    if (!bs || !bs->bits || idx >= bs->num_bits) return false;

    size_t word = idx / 64;
    size_t bit = idx % 64;

    return (bs->bits[word] & (1ULL << bit)) != 0;
}

/*
 * Count set bits (popcount)
 */
size_t cmap_bitset_popcount(cmap_bitset_t *bs)
{
    if (!bs || !bs->bits) return 0;

    if (bs->count_valid) {
        return bs->num_set;
    }

    bs->num_set = cmap_bitset_popcount_simd(bs->bits, bs->num_words);
    bs->count_valid = true;

    return bs->num_set;
}

/*
 * AND two bitsets (dst &= src)
 */
void cmap_bitset_and(cmap_bitset_t *dst, const cmap_bitset_t *src)
{
    if (!dst || !src || !dst->bits || !src->bits) return;

    size_t num_words = CMAP_MIN(dst->num_words, src->num_words);
    cmap_bitset_and_simd(dst->bits, src->bits, num_words);

    /* Clear remaining words in dst if src is shorter */
    for (size_t i = num_words; i < dst->num_words; i++) {
        dst->bits[i] = 0;
    }

    dst->count_valid = false;
}

/*
 * OR two bitsets (dst |= src)
 */
void cmap_bitset_or(cmap_bitset_t *dst, const cmap_bitset_t *src)
{
    if (!dst || !src || !dst->bits || !src->bits) return;

    size_t num_words = CMAP_MIN(dst->num_words, src->num_words);
    cmap_bitset_or_simd(dst->bits, src->bits, num_words);

    dst->count_valid = false;
}

/*
 * XOR two bitsets (dst ^= src)
 */
void cmap_bitset_xor(cmap_bitset_t *dst, const cmap_bitset_t *src)
{
    if (!dst || !src || !dst->bits || !src->bits) return;

    size_t num_words = CMAP_MIN(dst->num_words, src->num_words);

    for (size_t i = 0; i < num_words; i++) {
        dst->bits[i] ^= src->bits[i];
    }

    dst->count_valid = false;
}

/*
 * NOT (invert all bits)
 */
void cmap_bitset_not(cmap_bitset_t *bs)
{
    if (!bs || !bs->bits) return;

    for (size_t i = 0; i < bs->num_words; i++) {
        bs->bits[i] = ~bs->bits[i];
    }

    /* Clear unused bits in last word */
    size_t extra = bs->num_bits % 64;
    if (extra > 0) {
        bs->bits[bs->num_words - 1] &= (1ULL << extra) - 1;
    }

    if (bs->count_valid) {
        bs->num_set = bs->num_bits - bs->num_set;
    }
}

/*
 * Iterate: find next set bit
 *
 * Start with *pos = 0, returns -1 when no more bits.
 */
int cmap_bitset_next(const cmap_bitset_t *bs, size_t *pos)
{
    if (!bs || !bs->bits || !pos) return -1;

    size_t start = *pos;
    if (start >= bs->num_bits) return -1;

    size_t word_idx = start / 64;
    size_t bit_idx = start % 64;

    /* Check current word starting from bit_idx */
    if (word_idx < bs->num_words) {
        uint64_t word = bs->bits[word_idx] >> bit_idx;
        if (word) {
            int offset = __builtin_ctzll(word);
            size_t result = word_idx * 64 + bit_idx + offset;
            if (result < bs->num_bits) {
                *pos = result + 1;
                return (int)result;
            }
        }
        word_idx++;
    }

    /* Check remaining words */
    while (word_idx < bs->num_words) {
        uint64_t word = bs->bits[word_idx];
        if (word) {
            int offset = __builtin_ctzll(word);
            size_t result = word_idx * 64 + offset;
            if (result < bs->num_bits) {
                *pos = result + 1;
                return (int)result;
            }
        }
        word_idx++;
    }

    *pos = bs->num_bits;
    return -1;
}

/*
 * Copy a bitset
 */
cmap_error_t cmap_bitset_copy(cmap_bitset_t *dst, const cmap_bitset_t *src)
{
    if (!dst || !src) return CMAP_ERR_NULL_PTR;

    if (!dst->bits || dst->num_words < src->num_words) {
        free(dst->bits);
        dst->bits = malloc(src->num_words * sizeof(uint64_t));
        if (!dst->bits) {
            return CMAP_ERR_OUT_OF_MEMORY;
        }
    }

    memcpy(dst->bits, src->bits, src->num_words * sizeof(uint64_t));
    dst->num_bits = src->num_bits;
    dst->num_words = src->num_words;
    dst->num_set = src->num_set;
    dst->count_valid = src->count_valid;

    return CMAP_OK;
}

/*
 * Get indices of all set bits as an array
 */
size_t cmap_bitset_to_indices(const cmap_bitset_t *bs, size_t *indices, size_t max_indices)
{
    if (!bs || !bs->bits || !indices || max_indices == 0) return 0;

    size_t count = 0;
    size_t pos = 0;
    int idx;

    while (count < max_indices && (idx = cmap_bitset_next(bs, &pos)) >= 0) {
        indices[count++] = (size_t)idx;
    }

    return count;
}

/*
 * Print bitset summary (for debugging)
 */
void cmap_bitset_print(const cmap_bitset_t *bs, const char *name)
{
    if (!bs) {
        printf("%s: (null)\n", name ? name : "bitset");
        return;
    }

    printf("%s: %zu bits, %zu words, %zu set%s\n",
           name ? name : "bitset",
           bs->num_bits,
           bs->num_words,
           bs->count_valid ? bs->num_set : 0,
           bs->count_valid ? "" : " (count invalid)");

    /* Print first few set bits */
    if (bs->bits && bs->num_set > 0) {
        printf("  First set bits: ");
        size_t pos = 0;
        int idx;
        int shown = 0;
        while (shown < 10 && (idx = cmap_bitset_next(bs, &pos)) >= 0) {
            printf("%d ", idx);
            shown++;
        }
        if (bs->num_set > 10) {
            printf("... (%zu more)", bs->num_set - 10);
        }
        printf("\n");
    }
}
