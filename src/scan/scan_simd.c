/*
 * CMAP - SIMD-optimized scan operations
 *
 * This module implements vectorized scans using AVX-512.
 * Falls back to scalar operations when AVX-512 is not available.
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#ifdef CMAP_HAVE_AVX512
#include <immintrin.h>
#endif

#include "cmap/cmap.h"

/*
 * Scalar scan: count >= threshold
 *
 * Baseline implementation for comparison and fallback.
 */
static size_t scan_ge_scalar(const uint32_t *col, size_t len,
                              uint32_t threshold, uint64_t *bitset)
{
    size_t count = 0;

    for (size_t i = 0; i < len; i++) {
        if (col[i] >= threshold) {
            bitset[i / 64] |= (1ULL << (i % 64));
            count++;
        }
    }

    return count;
}

/*
 * Scalar scan: count <= threshold
 */
static size_t scan_le_scalar(const uint32_t *col, size_t len,
                              uint32_t threshold, uint64_t *bitset)
{
    size_t count = 0;

    for (size_t i = 0; i < len; i++) {
        if (col[i] <= threshold) {
            bitset[i / 64] |= (1ULL << (i % 64));
            count++;
        }
    }

    return count;
}

#ifdef CMAP_HAVE_AVX512

/*
 * AVX-512 scan: uint32 column >= threshold
 *
 * Processes 16 elements per iteration.
 * Returns number of matches.
 */
size_t cmap_scan_simd_ge_u32(const uint32_t *col, size_t len,
                              uint32_t threshold, uint64_t *bitset)
{
    size_t count = 0;
    size_t i = 0;

    /* Clear bitset first */
    size_t num_words = (len + 63) / 64;
    memset(bitset, 0, num_words * sizeof(uint64_t));

    /* AVX-512 processes 16 x 32-bit integers at once */
    __m512i thresh_vec = _mm512_set1_epi32((int)threshold);

    /* Process 16 elements at a time */
    size_t vec_end = len & ~15ULL;

    for (; i < vec_end; i += 16) {
        /* Load 16 values */
        __m512i values = _mm512_loadu_si512(&col[i]);

        /* Compare: values >= threshold */
        /* Note: _mm512_cmpge_epu32_mask compares unsigned */
        __mmask16 mask = _mm512_cmpge_epu32_mask(values, thresh_vec);

        if (mask) {
            /* Convert mask to bitset positions */
            size_t word_idx = i / 64;
            size_t bit_offset = i % 64;

            if (bit_offset + 16 <= 64) {
                /* All 16 bits fit in one word */
                bitset[word_idx] |= ((uint64_t)mask << bit_offset);
            } else {
                /* Spans two words */
                bitset[word_idx] |= ((uint64_t)mask << bit_offset);
                bitset[word_idx + 1] |= ((uint64_t)mask >> (64 - bit_offset));
            }

            count += __builtin_popcount(mask);
        }
    }

    /* Scalar remainder */
    for (; i < len; i++) {
        if (col[i] >= threshold) {
            bitset[i / 64] |= (1ULL << (i % 64));
            count++;
        }
    }

    return count;
}

/*
 * AVX-512 scan: uint32 column <= threshold
 */
size_t cmap_scan_simd_le_u32(const uint32_t *col, size_t len,
                              uint32_t threshold, uint64_t *bitset)
{
    size_t count = 0;
    size_t i = 0;

    size_t num_words = (len + 63) / 64;
    memset(bitset, 0, num_words * sizeof(uint64_t));

    __m512i thresh_vec = _mm512_set1_epi32((int)threshold);
    size_t vec_end = len & ~15ULL;

    for (; i < vec_end; i += 16) {
        __m512i values = _mm512_loadu_si512(&col[i]);
        __mmask16 mask = _mm512_cmple_epu32_mask(values, thresh_vec);

        if (mask) {
            size_t word_idx = i / 64;
            size_t bit_offset = i % 64;

            if (bit_offset + 16 <= 64) {
                bitset[word_idx] |= ((uint64_t)mask << bit_offset);
            } else {
                bitset[word_idx] |= ((uint64_t)mask << bit_offset);
                bitset[word_idx + 1] |= ((uint64_t)mask >> (64 - bit_offset));
            }

            count += __builtin_popcount(mask);
        }
    }

    for (; i < len; i++) {
        if (col[i] <= threshold) {
            bitset[i / 64] |= (1ULL << (i % 64));
            count++;
        }
    }

    return count;
}

/*
 * AVX-512 scan: uint32 column > threshold
 */
size_t cmap_scan_simd_gt_u32(const uint32_t *col, size_t len,
                              uint32_t threshold, uint64_t *bitset)
{
    size_t count = 0;
    size_t i = 0;

    size_t num_words = (len + 63) / 64;
    memset(bitset, 0, num_words * sizeof(uint64_t));

    __m512i thresh_vec = _mm512_set1_epi32((int)threshold);
    size_t vec_end = len & ~15ULL;

    for (; i < vec_end; i += 16) {
        __m512i values = _mm512_loadu_si512(&col[i]);
        __mmask16 mask = _mm512_cmpgt_epu32_mask(values, thresh_vec);

        if (mask) {
            size_t word_idx = i / 64;
            size_t bit_offset = i % 64;

            if (bit_offset + 16 <= 64) {
                bitset[word_idx] |= ((uint64_t)mask << bit_offset);
            } else {
                bitset[word_idx] |= ((uint64_t)mask << bit_offset);
                bitset[word_idx + 1] |= ((uint64_t)mask >> (64 - bit_offset));
            }

            count += __builtin_popcount(mask);
        }
    }

    for (; i < len; i++) {
        if (col[i] > threshold) {
            bitset[i / 64] |= (1ULL << (i % 64));
            count++;
        }
    }

    return count;
}

/*
 * AVX-512 scan: uint32 column < threshold
 */
size_t cmap_scan_simd_lt_u32(const uint32_t *col, size_t len,
                              uint32_t threshold, uint64_t *bitset)
{
    size_t count = 0;
    size_t i = 0;

    size_t num_words = (len + 63) / 64;
    memset(bitset, 0, num_words * sizeof(uint64_t));

    __m512i thresh_vec = _mm512_set1_epi32((int)threshold);
    size_t vec_end = len & ~15ULL;

    for (; i < vec_end; i += 16) {
        __m512i values = _mm512_loadu_si512(&col[i]);
        __mmask16 mask = _mm512_cmplt_epu32_mask(values, thresh_vec);

        if (mask) {
            size_t word_idx = i / 64;
            size_t bit_offset = i % 64;

            if (bit_offset + 16 <= 64) {
                bitset[word_idx] |= ((uint64_t)mask << bit_offset);
            } else {
                bitset[word_idx] |= ((uint64_t)mask << bit_offset);
                bitset[word_idx + 1] |= ((uint64_t)mask >> (64 - bit_offset));
            }

            count += __builtin_popcount(mask);
        }
    }

    for (; i < len; i++) {
        if (col[i] < threshold) {
            bitset[i / 64] |= (1ULL << (i % 64));
            count++;
        }
    }

    return count;
}

/*
 * AVX-512 scan: uint8 column == value (for tier matching)
 */
size_t cmap_scan_simd_eq_u8(const uint8_t *col, size_t len,
                             uint8_t value, uint64_t *bitset)
{
    size_t count = 0;
    size_t i = 0;

    size_t num_words = (len + 63) / 64;
    memset(bitset, 0, num_words * sizeof(uint64_t));

    /* AVX-512 processes 64 x 8-bit integers at once */
    __m512i val_vec = _mm512_set1_epi8((char)value);
    size_t vec_end = len & ~63ULL;

    for (; i < vec_end; i += 64) {
        __m512i values = _mm512_loadu_si512(&col[i]);
        __mmask64 mask = _mm512_cmpeq_epi8_mask(values, val_vec);

        if (mask) {
            size_t word_idx = i / 64;
            bitset[word_idx] = mask;
            count += __builtin_popcountll(mask);
        }
    }

    for (; i < len; i++) {
        if (col[i] == value) {
            bitset[i / 64] |= (1ULL << (i % 64));
            count++;
        }
    }

    return count;
}

/*
 * AVX-512 bitset AND operation
 */
void cmap_bitset_and_simd(uint64_t *dst, const uint64_t *src, size_t num_words)
{
    size_t i = 0;
    size_t vec_end = num_words & ~7ULL;  /* 8 x 64-bit = 512 bits */

    for (; i < vec_end; i += 8) {
        __m512i a = _mm512_loadu_si512(&dst[i]);
        __m512i b = _mm512_loadu_si512(&src[i]);
        __m512i result = _mm512_and_si512(a, b);
        _mm512_storeu_si512(&dst[i], result);
    }

    for (; i < num_words; i++) {
        dst[i] &= src[i];
    }
}

/*
 * AVX-512 bitset OR operation
 */
void cmap_bitset_or_simd(uint64_t *dst, const uint64_t *src, size_t num_words)
{
    size_t i = 0;
    size_t vec_end = num_words & ~7ULL;

    for (; i < vec_end; i += 8) {
        __m512i a = _mm512_loadu_si512(&dst[i]);
        __m512i b = _mm512_loadu_si512(&src[i]);
        __m512i result = _mm512_or_si512(a, b);
        _mm512_storeu_si512(&dst[i], result);
    }

    for (; i < num_words; i++) {
        dst[i] |= src[i];
    }
}

/*
 * AVX-512 popcount for bitset
 */
size_t cmap_bitset_popcount_simd(const uint64_t *bits, size_t num_words)
{
    size_t count = 0;
    size_t i = 0;

    /* Use AVX-512 VPOPCNTDQ if available (Ice Lake+) */
#ifdef __AVX512VPOPCNTDQ__
    size_t vec_end = num_words & ~7ULL;
    __m512i total = _mm512_setzero_si512();

    for (; i < vec_end; i += 8) {
        __m512i v = _mm512_loadu_si512(&bits[i]);
        __m512i popcnt = _mm512_popcnt_epi64(v);
        total = _mm512_add_epi64(total, popcnt);
    }

    /* Horizontal sum */
    count = _mm512_reduce_add_epi64(total);
#endif

    /* Scalar remainder (or full scalar if no VPOPCNTDQ) */
    for (; i < num_words; i++) {
        count += __builtin_popcountll(bits[i]);
    }

    return count;
}

#else /* No AVX-512 */

/*
 * Fallback scalar implementations
 */

size_t cmap_scan_simd_ge_u32(const uint32_t *col, size_t len,
                              uint32_t threshold, uint64_t *bitset)
{
    size_t num_words = (len + 63) / 64;
    memset(bitset, 0, num_words * sizeof(uint64_t));
    return scan_ge_scalar(col, len, threshold, bitset);
}

size_t cmap_scan_simd_le_u32(const uint32_t *col, size_t len,
                              uint32_t threshold, uint64_t *bitset)
{
    size_t num_words = (len + 63) / 64;
    memset(bitset, 0, num_words * sizeof(uint64_t));
    return scan_le_scalar(col, len, threshold, bitset);
}

size_t cmap_scan_simd_gt_u32(const uint32_t *col, size_t len,
                              uint32_t threshold, uint64_t *bitset)
{
    size_t num_words = (len + 63) / 64;
    memset(bitset, 0, num_words * sizeof(uint64_t));

    size_t count = 0;
    for (size_t i = 0; i < len; i++) {
        if (col[i] > threshold) {
            bitset[i / 64] |= (1ULL << (i % 64));
            count++;
        }
    }
    return count;
}

size_t cmap_scan_simd_lt_u32(const uint32_t *col, size_t len,
                              uint32_t threshold, uint64_t *bitset)
{
    size_t num_words = (len + 63) / 64;
    memset(bitset, 0, num_words * sizeof(uint64_t));

    size_t count = 0;
    for (size_t i = 0; i < len; i++) {
        if (col[i] < threshold) {
            bitset[i / 64] |= (1ULL << (i % 64));
            count++;
        }
    }
    return count;
}

size_t cmap_scan_simd_eq_u8(const uint8_t *col, size_t len,
                             uint8_t value, uint64_t *bitset)
{
    size_t num_words = (len + 63) / 64;
    memset(bitset, 0, num_words * sizeof(uint64_t));

    size_t count = 0;
    for (size_t i = 0; i < len; i++) {
        if (col[i] == value) {
            bitset[i / 64] |= (1ULL << (i % 64));
            count++;
        }
    }
    return count;
}

void cmap_bitset_and_simd(uint64_t *dst, const uint64_t *src, size_t num_words)
{
    for (size_t i = 0; i < num_words; i++) {
        dst[i] &= src[i];
    }
}

void cmap_bitset_or_simd(uint64_t *dst, const uint64_t *src, size_t num_words)
{
    for (size_t i = 0; i < num_words; i++) {
        dst[i] |= src[i];
    }
}

size_t cmap_bitset_popcount_simd(const uint64_t *bits, size_t num_words)
{
    size_t count = 0;
    for (size_t i = 0; i < num_words; i++) {
        count += __builtin_popcountll(bits[i]);
    }
    return count;
}

#endif /* CMAP_HAVE_AVX512 */

/*
 * Generic scan dispatcher
 */
size_t cmap_scan_simd(const void *col, size_t len, size_t elem_size,
                       cmap_pred_op_t op, uint32_t value, uint64_t *bitset)
{
    if (elem_size == sizeof(uint32_t)) {
        const uint32_t *col32 = col;
        switch (op) {
            case CMAP_OP_GE:
                return cmap_scan_simd_ge_u32(col32, len, value, bitset);
            case CMAP_OP_LE:
                return cmap_scan_simd_le_u32(col32, len, value, bitset);
            case CMAP_OP_GT:
                return cmap_scan_simd_gt_u32(col32, len, value, bitset);
            case CMAP_OP_LT:
                return cmap_scan_simd_lt_u32(col32, len, value, bitset);
            default:
                return 0;
        }
    } else if (elem_size == sizeof(uint8_t) && op == CMAP_OP_EQ) {
        return cmap_scan_simd_eq_u8(col, len, (uint8_t)value, bitset);
    }

    return 0;
}

/*
 * Check if SIMD acceleration is available
 */
bool cmap_simd_available(void)
{
#ifdef CMAP_HAVE_AVX512
    /* Check CPUID for AVX-512 support */
    unsigned int eax, ebx, ecx, edx;
    __asm__ __volatile__ (
        "cpuid"
        : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
        : "a"(7), "c"(0)
    );

    /* Check AVX512F bit (bit 16 of EBX) */
    return (ebx & (1 << 16)) != 0;
#else
    return false;
#endif
}
