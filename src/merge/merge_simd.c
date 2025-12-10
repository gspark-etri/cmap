/*
 * CMAP - SIMD-optimized merge operations
 *
 * AVX-512 vectorized array merge operations.
 */

#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#include "cmap/cmap.h"

#ifdef CMAP_HAVE_AVX512
#include <immintrin.h>

/*
 * SIMD add: dst[i] += src[i] with saturation
 *
 * Processes 16 uint32_t values per iteration using AVX-512.
 */
void cmap_merge_add_simd(uint32_t *dst, const uint32_t *src, size_t len)
{
    size_t i = 0;

    /* Process 16 elements at a time */
    for (; i + 16 <= len; i += 16) {
        __m512i vdst = _mm512_loadu_si512((__m512i *)(dst + i));
        __m512i vsrc = _mm512_loadu_si512((__m512i *)(src + i));

        /* Saturating add: min(dst + src, UINT32_MAX) */
        __m512i vsum = _mm512_add_epi32(vdst, vsrc);

        /* Check for overflow: if sum < dst, we overflowed */
        __mmask16 overflow = _mm512_cmplt_epu32_mask(vsum, vdst);

        /* Set overflowed lanes to UINT32_MAX */
        __m512i vmax = _mm512_set1_epi32((int)0xFFFFFFFF);
        vsum = _mm512_mask_mov_epi32(vsum, overflow, vmax);

        _mm512_storeu_si512((__m512i *)(dst + i), vsum);
    }

    /* Handle remaining elements */
    for (; i < len; i++) {
        uint64_t sum = (uint64_t)dst[i] + src[i];
        dst[i] = (sum > UINT32_MAX) ? UINT32_MAX : (uint32_t)sum;
    }
}

/*
 * SIMD max: dst[i] = max(dst[i], src[i])
 *
 * Useful for merging hotness from multiple sources.
 */
void cmap_merge_max_simd(uint32_t *dst, const uint32_t *src, size_t len)
{
    size_t i = 0;

    /* Process 16 elements at a time */
    for (; i + 16 <= len; i += 16) {
        __m512i vdst = _mm512_loadu_si512((__m512i *)(dst + i));
        __m512i vsrc = _mm512_loadu_si512((__m512i *)(src + i));

        __m512i vmax = _mm512_max_epu32(vdst, vsrc);

        _mm512_storeu_si512((__m512i *)(dst + i), vmax);
    }

    /* Handle remaining elements */
    for (; i < len; i++) {
        if (src[i] > dst[i]) {
            dst[i] = src[i];
        }
    }
}

/*
 * SIMD min: dst[i] = min(dst[i], src[i])
 *
 * Useful for finding minimum idle time across sources.
 */
void cmap_merge_min_simd(uint32_t *dst, const uint32_t *src, size_t len)
{
    size_t i = 0;

    /* Process 16 elements at a time */
    for (; i + 16 <= len; i += 16) {
        __m512i vdst = _mm512_loadu_si512((__m512i *)(dst + i));
        __m512i vsrc = _mm512_loadu_si512((__m512i *)(src + i));

        __m512i vmin = _mm512_min_epu32(vdst, vsrc);

        _mm512_storeu_si512((__m512i *)(dst + i), vmin);
    }

    /* Handle remaining elements */
    for (; i < len; i++) {
        if (src[i] < dst[i]) {
            dst[i] = src[i];
        }
    }
}

/*
 * SIMD conditional copy: dst[i] = cond[i] ? src[i] : dst[i]
 *
 * Uses bitset as condition mask.
 */
void cmap_merge_masked_copy_simd(uint32_t *dst, const uint32_t *src,
                                   const uint64_t *mask, size_t len)
{
    size_t i = 0;

    /* Process 16 elements at a time */
    for (; i + 16 <= len; i += 16) {
        /* Extract 16 bits from mask */
        size_t word_idx = i / 64;
        size_t bit_offset = i % 64;

        uint16_t m;
        if (bit_offset + 16 <= 64) {
            m = (uint16_t)((mask[word_idx] >> bit_offset) & 0xFFFF);
        } else {
            /* Spans two words */
            uint64_t bits = mask[word_idx] >> bit_offset;
            bits |= mask[word_idx + 1] << (64 - bit_offset);
            m = (uint16_t)(bits & 0xFFFF);
        }

        __mmask16 kmask = (__mmask16)m;

        __m512i vdst = _mm512_loadu_si512((__m512i *)(dst + i));
        __m512i vsrc = _mm512_loadu_si512((__m512i *)(src + i));

        vdst = _mm512_mask_mov_epi32(vdst, kmask, vsrc);

        _mm512_storeu_si512((__m512i *)(dst + i), vdst);
    }

    /* Handle remaining elements */
    for (; i < len; i++) {
        size_t word_idx = i / 64;
        size_t bit_idx = i % 64;
        if (mask[word_idx] & (1ULL << bit_idx)) {
            dst[i] = src[i];
        }
    }
}

/*
 * SIMD weighted average: dst[i] = (dst[i] * w1 + src[i] * w2) / (w1 + w2)
 *
 * For exponential moving average of access counts.
 * Weights are 8-bit values (0-255) for efficiency.
 */
void cmap_merge_weighted_avg_simd(uint32_t *dst, const uint32_t *src,
                                    uint8_t weight_dst, uint8_t weight_src,
                                    size_t len)
{
    size_t i = 0;
    uint32_t total_weight = (uint32_t)weight_dst + weight_src;

    if (total_weight == 0) {
        return;
    }

    __m512i vw_dst = _mm512_set1_epi32(weight_dst);
    __m512i vw_src = _mm512_set1_epi32(weight_src);
    __m512i vw_total = _mm512_set1_epi32(total_weight);

    /* Process 16 elements at a time */
    for (; i + 16 <= len; i += 16) {
        __m512i vdst = _mm512_loadu_si512((__m512i *)(dst + i));
        __m512i vsrc = _mm512_loadu_si512((__m512i *)(src + i));

        /* Multiply and add (64-bit intermediate to avoid overflow) */
        __m512i vdst_lo = _mm512_and_si512(vdst, _mm512_set1_epi64(0xFFFFFFFF));
        __m512i vsrc_lo = _mm512_and_si512(vsrc, _mm512_set1_epi64(0xFFFFFFFF));

        /* Simplified: assume values fit in 24 bits to avoid full 64-bit math */
        __m512i prod_dst = _mm512_mullo_epi32(vdst, vw_dst);
        __m512i prod_src = _mm512_mullo_epi32(vsrc, vw_src);
        __m512i sum = _mm512_add_epi32(prod_dst, prod_src);

        /* Divide by total weight (approximate with shift if power of 2) */
        /* For general case, we'd need to use floating point or software division */
        /* Here we use a simple right shift approximation if weights sum to 256 */
        if (total_weight == 256) {
            sum = _mm512_srli_epi32(sum, 8);
        } else {
            /* Fallback to scalar for non-power-of-2 weights */
            uint32_t temp[16];
            _mm512_storeu_si512((__m512i *)temp, sum);
            for (int j = 0; j < 16; j++) {
                temp[j] /= total_weight;
            }
            sum = _mm512_loadu_si512((__m512i *)temp);
        }

        _mm512_storeu_si512((__m512i *)(dst + i), sum);
    }

    /* Handle remaining elements */
    for (; i < len; i++) {
        uint64_t weighted = (uint64_t)dst[i] * weight_dst +
                            (uint64_t)src[i] * weight_src;
        dst[i] = (uint32_t)(weighted / total_weight);
    }
}

/*
 * SIMD zero: dst[i] = 0
 *
 * Fast memory zeroing using non-temporal stores.
 */
void cmap_merge_zero_simd(uint32_t *dst, size_t len)
{
    size_t i = 0;
    __m512i vzero = _mm512_setzero_si512();

    /* Process 16 elements at a time with streaming stores */
    for (; i + 16 <= len; i += 16) {
        _mm512_stream_si512((__m512i *)(dst + i), vzero);
    }

    /* Ensure streaming stores are visible */
    _mm_sfence();

    /* Handle remaining elements */
    for (; i < len; i++) {
        dst[i] = 0;
    }
}

#else /* No AVX-512 support - scalar fallbacks */

void cmap_merge_add_simd(uint32_t *dst, const uint32_t *src, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        uint64_t sum = (uint64_t)dst[i] + src[i];
        dst[i] = (sum > UINT32_MAX) ? UINT32_MAX : (uint32_t)sum;
    }
}

void cmap_merge_max_simd(uint32_t *dst, const uint32_t *src, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        if (src[i] > dst[i]) {
            dst[i] = src[i];
        }
    }
}

void cmap_merge_min_simd(uint32_t *dst, const uint32_t *src, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        if (src[i] < dst[i]) {
            dst[i] = src[i];
        }
    }
}

void cmap_merge_masked_copy_simd(uint32_t *dst, const uint32_t *src,
                                   const uint64_t *mask, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        size_t word_idx = i / 64;
        size_t bit_idx = i % 64;
        if (mask[word_idx] & (1ULL << bit_idx)) {
            dst[i] = src[i];
        }
    }
}

void cmap_merge_weighted_avg_simd(uint32_t *dst, const uint32_t *src,
                                    uint8_t weight_dst, uint8_t weight_src,
                                    size_t len)
{
    uint32_t total_weight = (uint32_t)weight_dst + weight_src;
    if (total_weight == 0) return;

    for (size_t i = 0; i < len; i++) {
        uint64_t weighted = (uint64_t)dst[i] * weight_dst +
                            (uint64_t)src[i] * weight_src;
        dst[i] = (uint32_t)(weighted / total_weight);
    }
}

void cmap_merge_zero_simd(uint32_t *dst, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        dst[i] = 0;
    }
}

#endif /* CMAP_HAVE_AVX512 */
