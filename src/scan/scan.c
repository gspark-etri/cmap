/*
 * CMAP - Scan engine main module
 *
 * Coordinates scanning operations using SIMD, IAA, or scalar backends.
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cmap/cmap.h"

/* External SIMD functions */
extern size_t cmap_scan_simd_ge_u32(const uint32_t *col, size_t len,
                                     uint32_t threshold, uint64_t *bitset);
extern size_t cmap_scan_simd_le_u32(const uint32_t *col, size_t len,
                                     uint32_t threshold, uint64_t *bitset);
extern size_t cmap_scan_simd_gt_u32(const uint32_t *col, size_t len,
                                     uint32_t threshold, uint64_t *bitset);
extern size_t cmap_scan_simd_lt_u32(const uint32_t *col, size_t len,
                                     uint32_t threshold, uint64_t *bitset);
extern size_t cmap_scan_simd_eq_u8(const uint8_t *col, size_t len,
                                    uint8_t value, uint64_t *bitset);
extern void cmap_bitset_and_simd(uint64_t *dst, const uint64_t *src, size_t num_words);
extern void cmap_bitset_or_simd(uint64_t *dst, const uint64_t *src, size_t num_words);
extern size_t cmap_bitset_popcount_simd(const uint64_t *bits, size_t num_words);

/*
 * Get current time in microseconds
 */
static uint64_t get_time_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000000ULL + ts.tv_nsec / 1000;
}

/*
 * Get column pointer and element size for a column ID
 */
static const void *get_column_ptr(const cmap_columns_t *cols,
                                   cmap_column_id_t col_id,
                                   size_t *elem_size)
{
    switch (col_id) {
        case CMAP_COL_COUNT:
            *elem_size = sizeof(uint32_t);
            return cols->count;
        case CMAP_COL_IDLE:
            *elem_size = sizeof(uint32_t);
            return cols->idle;
        case CMAP_COL_TIER:
            *elem_size = sizeof(uint8_t);
            return cols->tier;
        case CMAP_COL_AOL:
            *elem_size = sizeof(uint32_t);
            return cols->aol;
        case CMAP_COL_FLAGS:
            *elem_size = sizeof(uint16_t);
            return cols->flags;
        default:
            *elem_size = 0;
            return NULL;
    }
}

/*
 * Scan a single condition
 */
static cmap_error_t scan_condition(const cmap_columns_t *cols,
                                    const cmap_condition_t *cond,
                                    cmap_bitset_t *result)
{
    const void *col_ptr;
    size_t elem_size;
    size_t matches;

    col_ptr = get_column_ptr(cols, cond->column, &elem_size);
    if (!col_ptr) {
        return CMAP_ERR_INVALID_COLUMN;
    }

    /* Dispatch to appropriate scan function based on column type and operator */
    if (elem_size == sizeof(uint32_t)) {
        const uint32_t *col32 = col_ptr;

        switch (cond->op) {
            case CMAP_OP_GE:
                matches = cmap_scan_simd_ge_u32(col32, cols->used,
                                                 cond->value, result->bits);
                break;
            case CMAP_OP_LE:
                matches = cmap_scan_simd_le_u32(col32, cols->used,
                                                 cond->value, result->bits);
                break;
            case CMAP_OP_GT:
                matches = cmap_scan_simd_gt_u32(col32, cols->used,
                                                 cond->value, result->bits);
                break;
            case CMAP_OP_LT:
                matches = cmap_scan_simd_lt_u32(col32, cols->used,
                                                 cond->value, result->bits);
                break;
            case CMAP_OP_EQ:
                /* For uint32, use GE and LE combination */
                matches = cmap_scan_simd_ge_u32(col32, cols->used,
                                                 cond->value, result->bits);
                /* Then filter with LE */
                {
                    uint64_t *temp = calloc(result->num_words, sizeof(uint64_t));
                    if (temp) {
                        cmap_scan_simd_le_u32(col32, cols->used, cond->value, temp);
                        cmap_bitset_and_simd(result->bits, temp, result->num_words);
                        free(temp);
                    }
                }
                break;
            case CMAP_OP_NE:
                /* NE = NOT(EQ) - scan for EQ then invert */
                matches = cmap_scan_simd_ge_u32(col32, cols->used,
                                                 cond->value, result->bits);
                {
                    uint64_t *temp = calloc(result->num_words, sizeof(uint64_t));
                    if (temp) {
                        cmap_scan_simd_le_u32(col32, cols->used, cond->value, temp);
                        cmap_bitset_and_simd(result->bits, temp, result->num_words);
                        /* Invert */
                        for (size_t i = 0; i < result->num_words; i++) {
                            result->bits[i] = ~result->bits[i];
                        }
                        /* Mask off unused bits in last word */
                        size_t extra_bits = cols->used % 64;
                        if (extra_bits > 0) {
                            result->bits[result->num_words - 1] &= (1ULL << extra_bits) - 1;
                        }
                        free(temp);
                    }
                }
                break;
            default:
                return CMAP_ERR_INVALID_PREDICATE;
        }
    } else if (elem_size == sizeof(uint8_t)) {
        const uint8_t *col8 = col_ptr;

        if (cond->op == CMAP_OP_EQ) {
            matches = cmap_scan_simd_eq_u8(col8, cols->used,
                                           (uint8_t)cond->value, result->bits);
        } else {
            /* Other operators on uint8 - use scalar */
            matches = 0;
            for (size_t i = 0; i < cols->used; i++) {
                bool match = false;
                switch (cond->op) {
                    case CMAP_OP_GE: match = col8[i] >= cond->value; break;
                    case CMAP_OP_LE: match = col8[i] <= cond->value; break;
                    case CMAP_OP_GT: match = col8[i] > cond->value; break;
                    case CMAP_OP_LT: match = col8[i] < cond->value; break;
                    case CMAP_OP_NE: match = col8[i] != cond->value; break;
                    default: break;
                }
                if (match) {
                    result->bits[i / 64] |= (1ULL << (i % 64));
                    matches++;
                }
            }
        }
    } else {
        /* uint16 or other - scalar fallback */
        return CMAP_ERR_NOT_SUPPORTED;
    }

    result->num_set = matches;
    result->count_valid = true;
    (void)matches;  /* Avoid unused warning */

    return CMAP_OK;
}

/*
 * Main scan function
 *
 * Scans columns according to predicate and returns matching page indices
 * in a bitset.
 */
cmap_error_t cmap_scan_columns(const cmap_columns_t *cols,
                                const cmap_predicate_t *pred,
                                cmap_bitset_t *result,
                                cmap_stats_t *stats)
{
    cmap_error_t err;
    cmap_bitset_t temp = {0};
    uint64_t start_time;

    if (!cols || !pred || !result) {
        return CMAP_ERR_NULL_PTR;
    }

    if (pred->num_conditions == 0 || pred->num_conditions > CMAP_MAX_CONDITIONS) {
        return CMAP_ERR_INVALID_PREDICATE;
    }

    if (cols->used == 0) {
        /* Empty - nothing to scan */
        if (result->bits) {
            memset(result->bits, 0, result->num_words * sizeof(uint64_t));
        }
        result->num_set = 0;
        result->count_valid = true;
        return CMAP_OK;
    }

    start_time = get_time_us();

    /* Ensure result bitset is allocated */
    if (!result->bits || result->num_bits < cols->used) {
        if (result->bits) {
            free(result->bits);
        }
        result->num_bits = cols->used;
        result->num_words = (cols->used + 63) / 64;
        result->bits = calloc(result->num_words, sizeof(uint64_t));
        if (!result->bits) {
            return CMAP_ERR_OUT_OF_MEMORY;
        }
    }

    /* Allocate temp bitset for combining conditions */
    temp.num_bits = cols->used;
    temp.num_words = result->num_words;
    temp.bits = calloc(temp.num_words, sizeof(uint64_t));
    if (!temp.bits) {
        return CMAP_ERR_OUT_OF_MEMORY;
    }

    /* Process first condition directly into result */
    err = scan_condition(cols, &pred->conditions[0], result);
    if (err != CMAP_OK) {
        free(temp.bits);
        return err;
    }

    /* Process remaining conditions and combine */
    for (size_t i = 1; i < pred->num_conditions; i++) {
        memset(temp.bits, 0, temp.num_words * sizeof(uint64_t));

        err = scan_condition(cols, &pred->conditions[i], &temp);
        if (err != CMAP_OK) {
            free(temp.bits);
            return err;
        }

        if (pred->is_or) {
            /* OR: result |= temp */
            cmap_bitset_or_simd(result->bits, temp.bits, result->num_words);
        } else {
            /* AND: result &= temp */
            cmap_bitset_and_simd(result->bits, temp.bits, result->num_words);
        }
    }

    free(temp.bits);

    /* Update count */
    result->num_set = cmap_bitset_popcount_simd(result->bits, result->num_words);
    result->count_valid = true;

    /* Update stats */
    if (stats) {
        uint64_t elapsed = get_time_us() - start_time;
        stats->scans_total++;
        stats->scan_time_us += elapsed;
        stats->scan_pages_total += cols->used;
        stats->simd_ops++;  /* Assuming SIMD was used */
    }

    CMAP_LOG_DEBUG("Scan complete: %zu matches in %zu pages",
                   result->num_set, cols->used);

    return CMAP_OK;
}

/*
 * Convenience: scan for hot pages
 *
 * Hot = count >= threshold AND idle <= max_idle
 */
cmap_error_t cmap_scan_hot_pages(const cmap_columns_t *cols,
                                  uint32_t count_threshold,
                                  uint32_t max_idle,
                                  cmap_bitset_t *result,
                                  cmap_stats_t *stats)
{
    cmap_condition_t conds[2] = {
        { CMAP_COL_COUNT, CMAP_OP_GE, count_threshold },
        { CMAP_COL_IDLE, CMAP_OP_LE, max_idle }
    };
    cmap_predicate_t pred = {
        .conditions = conds,
        .num_conditions = 2,
        .is_or = false  /* AND */
    };

    return cmap_scan_columns(cols, &pred, result, stats);
}

/*
 * Convenience: scan for cold pages
 *
 * Cold = idle >= threshold
 */
cmap_error_t cmap_scan_cold_pages(const cmap_columns_t *cols,
                                   uint32_t idle_threshold,
                                   cmap_bitset_t *result,
                                   cmap_stats_t *stats)
{
    cmap_condition_t conds[1] = {
        { CMAP_COL_IDLE, CMAP_OP_GE, idle_threshold }
    };
    cmap_predicate_t pred = {
        .conditions = conds,
        .num_conditions = 1,
        .is_or = false
    };

    return cmap_scan_columns(cols, &pred, result, stats);
}

/*
 * Scan for pages in a specific tier
 */
cmap_error_t cmap_scan_tier(const cmap_columns_t *cols,
                             cmap_tier_t tier,
                             cmap_bitset_t *result,
                             cmap_stats_t *stats)
{
    cmap_condition_t conds[1] = {
        { CMAP_COL_TIER, CMAP_OP_EQ, (uint32_t)tier }
    };
    cmap_predicate_t pred = {
        .conditions = conds,
        .num_conditions = 1,
        .is_or = false
    };

    return cmap_scan_columns(cols, &pred, result, stats);
}

/*
 * Combined scan: hot pages in a specific tier
 *
 * Useful for finding promotion candidates in DDR/CXL.
 */
cmap_error_t cmap_scan_hot_in_tier(const cmap_columns_t *cols,
                                    uint32_t count_threshold,
                                    cmap_tier_t tier,
                                    cmap_bitset_t *result,
                                    cmap_stats_t *stats)
{
    cmap_condition_t conds[2] = {
        { CMAP_COL_COUNT, CMAP_OP_GE, count_threshold },
        { CMAP_COL_TIER, CMAP_OP_EQ, (uint32_t)tier }
    };
    cmap_predicate_t pred = {
        .conditions = conds,
        .num_conditions = 2,
        .is_or = false
    };

    return cmap_scan_columns(cols, &pred, result, stats);
}

/*
 * Combined scan: cold pages in HBM (demotion candidates)
 */
cmap_error_t cmap_scan_cold_in_hbm(const cmap_columns_t *cols,
                                    uint32_t idle_threshold,
                                    cmap_bitset_t *result,
                                    cmap_stats_t *stats)
{
    cmap_condition_t conds[2] = {
        { CMAP_COL_IDLE, CMAP_OP_GE, idle_threshold },
        { CMAP_COL_TIER, CMAP_OP_EQ, (uint32_t)CMAP_TIER_HBM }
    };
    cmap_predicate_t pred = {
        .conditions = conds,
        .num_conditions = 2,
        .is_or = false
    };

    return cmap_scan_columns(cols, &pred, result, stats);
}
