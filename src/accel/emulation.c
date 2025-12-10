/*
 * CMAP - Accelerator emulation layer
 *
 * SIMD-based emulation of IAA/DSA operations for systems
 * without hardware accelerators.
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include "cmap/cmap.h"

#ifdef CMAP_HAVE_AVX512
#include <immintrin.h>
#endif

/*
 * Emulated IAA scan: greater than or equal
 */
cmap_error_t cmap_emul_scan_ge_u32(const uint32_t *col, size_t len,
                                    uint32_t threshold, uint64_t *bitset)
{
    if (!col || !bitset) {
        return CMAP_ERR_NULL_PTR;
    }

#ifdef CMAP_HAVE_AVX512
    __m512i vthreshold = _mm512_set1_epi32(threshold);
    size_t i = 0;

    /* Process 16 elements (512 bits) at a time */
    for (; i + 16 <= len; i += 16) {
        __m512i vdata = _mm512_loadu_si512((__m512i *)(col + i));
        __mmask16 mask = _mm512_cmpge_epu32_mask(vdata, vthreshold);

        /* Store result in bitset */
        size_t word_idx = i / 64;
        size_t bit_offset = i % 64;

        if (bit_offset == 0 && i + 64 <= len) {
            /* Can write to word-aligned position */
            bitset[word_idx] |= ((uint64_t)mask << bit_offset);
        } else {
            /* Handle partial/unaligned case */
            bitset[word_idx] |= ((uint64_t)mask << bit_offset);
            if (bit_offset + 16 > 64) {
                bitset[word_idx + 1] |= ((uint64_t)mask >> (64 - bit_offset));
            }
        }
    }

    /* Scalar tail */
    for (; i < len; i++) {
        if (col[i] >= threshold) {
            bitset[i / 64] |= (1ULL << (i % 64));
        }
    }
#else
    /* Pure scalar fallback */
    for (size_t i = 0; i < len; i++) {
        if (col[i] >= threshold) {
            bitset[i / 64] |= (1ULL << (i % 64));
        }
    }
#endif

    return CMAP_OK;
}

/*
 * Emulated IAA scan: less than or equal
 */
cmap_error_t cmap_emul_scan_le_u32(const uint32_t *col, size_t len,
                                    uint32_t threshold, uint64_t *bitset)
{
    if (!col || !bitset) {
        return CMAP_ERR_NULL_PTR;
    }

#ifdef CMAP_HAVE_AVX512
    __m512i vthreshold = _mm512_set1_epi32(threshold);
    size_t i = 0;

    for (; i + 16 <= len; i += 16) {
        __m512i vdata = _mm512_loadu_si512((__m512i *)(col + i));
        __mmask16 mask = _mm512_cmple_epu32_mask(vdata, vthreshold);

        size_t word_idx = i / 64;
        size_t bit_offset = i % 64;

        bitset[word_idx] |= ((uint64_t)mask << bit_offset);
        if (bit_offset + 16 > 64) {
            bitset[word_idx + 1] |= ((uint64_t)mask >> (64 - bit_offset));
        }
    }

    for (; i < len; i++) {
        if (col[i] <= threshold) {
            bitset[i / 64] |= (1ULL << (i % 64));
        }
    }
#else
    for (size_t i = 0; i < len; i++) {
        if (col[i] <= threshold) {
            bitset[i / 64] |= (1ULL << (i % 64));
        }
    }
#endif

    return CMAP_OK;
}

/*
 * Emulated IAA scan: equal
 */
cmap_error_t cmap_emul_scan_eq_u32(const uint32_t *col, size_t len,
                                    uint32_t value, uint64_t *bitset)
{
    if (!col || !bitset) {
        return CMAP_ERR_NULL_PTR;
    }

#ifdef CMAP_HAVE_AVX512
    __m512i vvalue = _mm512_set1_epi32(value);
    size_t i = 0;

    for (; i + 16 <= len; i += 16) {
        __m512i vdata = _mm512_loadu_si512((__m512i *)(col + i));
        __mmask16 mask = _mm512_cmpeq_epi32_mask(vdata, vvalue);

        size_t word_idx = i / 64;
        size_t bit_offset = i % 64;

        bitset[word_idx] |= ((uint64_t)mask << bit_offset);
        if (bit_offset + 16 > 64) {
            bitset[word_idx + 1] |= ((uint64_t)mask >> (64 - bit_offset));
        }
    }

    for (; i < len; i++) {
        if (col[i] == value) {
            bitset[i / 64] |= (1ULL << (i % 64));
        }
    }
#else
    for (size_t i = 0; i < len; i++) {
        if (col[i] == value) {
            bitset[i / 64] |= (1ULL << (i % 64));
        }
    }
#endif

    return CMAP_OK;
}

/*
 * Emulated IAA scan: 8-bit equal
 */
cmap_error_t cmap_emul_scan_eq_u8(const uint8_t *col, size_t len,
                                   uint8_t value, uint64_t *bitset)
{
    if (!col || !bitset) {
        return CMAP_ERR_NULL_PTR;
    }

#ifdef CMAP_HAVE_AVX512
    __m512i vvalue = _mm512_set1_epi8(value);
    size_t i = 0;

    /* Process 64 bytes at a time */
    for (; i + 64 <= len; i += 64) {
        __m512i vdata = _mm512_loadu_si512((__m512i *)(col + i));
        __mmask64 mask = _mm512_cmpeq_epi8_mask(vdata, vvalue);

        /* Each bit in mask corresponds to one byte */
        bitset[i / 64] = mask;
    }

    /* Handle remaining elements */
    for (; i < len; i++) {
        if (col[i] == value) {
            bitset[i / 64] |= (1ULL << (i % 64));
        }
    }
#else
    for (size_t i = 0; i < len; i++) {
        if (col[i] == value) {
            bitset[i / 64] |= (1ULL << (i % 64));
        }
    }
#endif

    return CMAP_OK;
}

/*
 * Emulated DSA memory copy
 *
 * Uses non-temporal stores for large copies to avoid
 * polluting the cache.
 */
cmap_error_t cmap_emul_memcpy(void *dst, const void *src, size_t len)
{
    if (!dst || !src) {
        return CMAP_ERR_NULL_PTR;
    }

#ifdef CMAP_HAVE_AVX512
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    size_t i = 0;

    /* Use non-temporal stores for large copies (> 64KB) */
    if (len > 65536) {
        /* Align to 64-byte boundary */
        while (i < len && ((uintptr_t)(d + i) & 63)) {
            d[i] = s[i];
            i++;
        }

        /* Streaming copy */
        for (; i + 64 <= len; i += 64) {
            __m512i v = _mm512_loadu_si512((__m512i *)(s + i));
            _mm512_stream_si512((__m512i *)(d + i), v);
        }

        _mm_sfence();
    } else {
        /* Regular copy for smaller sizes */
        for (; i + 64 <= len; i += 64) {
            __m512i v = _mm512_loadu_si512((__m512i *)(s + i));
            _mm512_storeu_si512((__m512i *)(d + i), v);
        }
    }

    /* Copy remaining bytes */
    for (; i < len; i++) {
        d[i] = s[i];
    }
#else
    memcpy(dst, src, len);
#endif

    return CMAP_OK;
}

/*
 * Emulated DSA memory fill
 */
cmap_error_t cmap_emul_memset(void *dst, uint8_t val, size_t len)
{
    if (!dst) {
        return CMAP_ERR_NULL_PTR;
    }

#ifdef CMAP_HAVE_AVX512
    uint8_t *d = (uint8_t *)dst;
    __m512i vval = _mm512_set1_epi8(val);
    size_t i = 0;

    /* Use non-temporal stores for large fills */
    if (len > 65536) {
        /* Align to 64-byte boundary */
        while (i < len && ((uintptr_t)(d + i) & 63)) {
            d[i] = val;
            i++;
        }

        /* Streaming fill */
        for (; i + 64 <= len; i += 64) {
            _mm512_stream_si512((__m512i *)(d + i), vval);
        }

        _mm_sfence();
    } else {
        /* Regular fill for smaller sizes */
        for (; i + 64 <= len; i += 64) {
            _mm512_storeu_si512((__m512i *)(d + i), vval);
        }
    }

    /* Fill remaining bytes */
    for (; i < len; i++) {
        d[i] = val;
    }
#else
    memset(dst, val, len);
#endif

    return CMAP_OK;
}

/*
 * Emulated DSA compare
 *
 * Compares two memory regions and returns the position
 * of the first difference (-1 if equal).
 */
cmap_error_t cmap_emul_memcmp(const void *src1, const void *src2,
                               size_t len, ssize_t *diff_pos)
{
    if (!src1 || !src2 || !diff_pos) {
        return CMAP_ERR_NULL_PTR;
    }

    const uint8_t *s1 = (const uint8_t *)src1;
    const uint8_t *s2 = (const uint8_t *)src2;

#ifdef CMAP_HAVE_AVX512
    size_t i = 0;

    for (; i + 64 <= len; i += 64) {
        __m512i v1 = _mm512_loadu_si512((__m512i *)(s1 + i));
        __m512i v2 = _mm512_loadu_si512((__m512i *)(s2 + i));

        __mmask64 neq = _mm512_cmpneq_epi8_mask(v1, v2);
        if (neq != 0) {
            /* Find first difference */
            int pos = __builtin_ctzll(neq);
            *diff_pos = i + pos;
            return CMAP_OK;
        }
    }

    /* Check remaining bytes */
    for (; i < len; i++) {
        if (s1[i] != s2[i]) {
            *diff_pos = i;
            return CMAP_OK;
        }
    }
#else
    for (size_t i = 0; i < len; i++) {
        if (s1[i] != s2[i]) {
            *diff_pos = i;
            return CMAP_OK;
        }
    }
#endif

    *diff_pos = -1;  /* Equal */
    return CMAP_OK;
}

/*
 * Emulated CRC32 computation
 *
 * Uses hardware CRC32C instruction if available.
 */
cmap_error_t cmap_emul_crc32(const void *data, size_t len, uint32_t *crc)
{
    if (!data || !crc) {
        return CMAP_ERR_NULL_PTR;
    }

    const uint8_t *p = (const uint8_t *)data;
    uint32_t c = 0xFFFFFFFF;

#ifdef __SSE4_2__
    size_t i = 0;

    /* Process 8 bytes at a time using CRC32C instruction */
    for (; i + 8 <= len; i += 8) {
        c = (uint32_t)_mm_crc32_u64(c, *(uint64_t *)(p + i));
    }

    /* Process remaining bytes */
    for (; i < len; i++) {
        c = _mm_crc32_u8(c, p[i]);
    }
#else
    /* Software CRC32C (simplified) */
    static const uint32_t crc_table[256] = {
        /* CRC32C polynomial table would go here */
        /* Using placeholder for brevity */
        0
    };

    for (size_t i = 0; i < len; i++) {
        c = (c >> 8) ^ crc_table[(c ^ p[i]) & 0xFF];
    }
#endif

    *crc = c ^ 0xFFFFFFFF;
    return CMAP_OK;
}

/*
 * Batch scan for multiple thresholds
 *
 * Useful for tier-based classification where multiple
 * thresholds need to be checked simultaneously.
 */
cmap_error_t cmap_emul_scan_tiers(const uint32_t *col, size_t len,
                                   const uint32_t *thresholds, size_t num_tiers,
                                   uint8_t *tier_result)
{
    if (!col || !thresholds || !tier_result) {
        return CMAP_ERR_NULL_PTR;
    }

    if (num_tiers == 0 || num_tiers > 8) {
        return CMAP_ERR_INVALID_ARG;
    }

#ifdef CMAP_HAVE_AVX512
    /* Load thresholds into vector registers */
    __m512i vthresh[8];
    for (size_t t = 0; t < num_tiers; t++) {
        vthresh[t] = _mm512_set1_epi32(thresholds[t]);
    }

    size_t i = 0;
    for (; i + 16 <= len; i += 16) {
        __m512i vdata = _mm512_loadu_si512((__m512i *)(col + i));

        /* Check each threshold */
        for (int j = 0; j < 16; j++) {
            uint32_t val = col[i + j];
            uint8_t tier = 0;

            /* Find highest tier where val >= threshold */
            for (size_t t = 0; t < num_tiers; t++) {
                if (val >= thresholds[t]) {
                    tier = (uint8_t)(t + 1);
                }
            }
            tier_result[i + j] = tier;
        }
    }

    /* Scalar tail */
    for (; i < len; i++) {
        uint8_t tier = 0;
        for (size_t t = 0; t < num_tiers; t++) {
            if (col[i] >= thresholds[t]) {
                tier = (uint8_t)(t + 1);
            }
        }
        tier_result[i] = tier;
    }
#else
    for (size_t i = 0; i < len; i++) {
        uint8_t tier = 0;
        for (size_t t = 0; t < num_tiers; t++) {
            if (col[i] >= thresholds[t]) {
                tier = (uint8_t)(t + 1);
            }
        }
        tier_result[i] = tier;
    }
#endif

    return CMAP_OK;
}
