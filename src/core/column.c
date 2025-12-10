/*
 * CMAP - Columnar metadata buffer management
 *
 * This module implements the Structure-of-Arrays (SoA) columnar layout
 * for page metadata. This design enables:
 * - Cache-efficient sequential scans
 * - SIMD/IAA vectorized operations
 * - Better memory locality when stored in HBM
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <sys/mman.h>

#include "cmap/cmap.h"

/* Forward declarations from numa.c */
extern void *cmap_numa_alloc(size_t size, int node);
extern void cmap_numa_free(void *ptr, size_t size);
extern int cmap_numa_mbind(void *ptr, size_t size, int node);

/* Alignment for SIMD operations (64 bytes for AVX-512) */
#define COLUMN_ALIGNMENT    64

/* Initial capacity (number of page slots) */
#define INITIAL_CAPACITY    (1024 * 1024)   /* 1M pages = 4GB tracked */

/* Growth factor when expanding */
#define GROWTH_FACTOR       2

/*
 * Calculate total memory needed for columns
 */
static size_t calc_columns_size(size_t capacity)
{
    size_t size = 0;

    /* Core columns */
    size += CMAP_ALIGN_UP(capacity * sizeof(uint32_t), COLUMN_ALIGNMENT);  /* count */
    size += CMAP_ALIGN_UP(capacity * sizeof(uint32_t), COLUMN_ALIGNMENT);  /* idle */
    size += CMAP_ALIGN_UP(capacity * sizeof(uint8_t), COLUMN_ALIGNMENT);   /* tier */

    /* Extended columns */
    size += CMAP_ALIGN_UP(capacity * sizeof(uint32_t), COLUMN_ALIGNMENT);  /* aol */
    size += CMAP_ALIGN_UP(capacity * sizeof(uint8_t), COLUMN_ALIGNMENT);   /* epoch_ts */
    size += CMAP_ALIGN_UP(capacity * sizeof(uint16_t), COLUMN_ALIGNMENT);  /* flags */

    /* Index mappings */
    size += CMAP_ALIGN_UP(capacity * sizeof(uint64_t), COLUMN_ALIGNMENT);  /* pfn_to_idx */
    size += CMAP_ALIGN_UP(capacity * sizeof(uint64_t), COLUMN_ALIGNMENT);  /* idx_to_pfn */

    return size;
}

/*
 * Allocate a single column array
 */
static void *alloc_column(size_t elem_size, size_t capacity, int numa_node)
{
    size_t size = CMAP_ALIGN_UP(capacity * elem_size, COLUMN_ALIGNMENT);
    void *ptr;

    if (numa_node >= 0) {
        ptr = cmap_numa_alloc(size, numa_node);
    } else {
        ptr = aligned_alloc(COLUMN_ALIGNMENT, size);
    }

    if (ptr) {
        memset(ptr, 0, size);
    }

    return ptr;
}

/*
 * Initialize column buffers
 *
 * @param cols      Column structure to initialize
 * @param capacity  Number of page slots to allocate
 * @param numa_node NUMA node for allocation (-1 for local)
 * @return          CMAP_OK on success, error code on failure
 */
cmap_error_t cmap_columns_init(cmap_columns_t *cols, size_t capacity, int numa_node)
{
    if (!cols) {
        return CMAP_ERR_NULL_PTR;
    }

    if (capacity == 0) {
        capacity = INITIAL_CAPACITY;
    }

    /* Round up to SIMD-friendly size */
    capacity = CMAP_ALIGN_UP(capacity, 64);

    memset(cols, 0, sizeof(*cols));

    /* Allocate core columns */
    cols->count = alloc_column(sizeof(uint32_t), capacity, numa_node);
    cols->idle = alloc_column(sizeof(uint32_t), capacity, numa_node);
    cols->tier = alloc_column(sizeof(uint8_t), capacity, numa_node);

    if (!cols->count || !cols->idle || !cols->tier) {
        goto fail;
    }

    /* Allocate extended columns */
    cols->aol = alloc_column(sizeof(uint32_t), capacity, numa_node);
    cols->epoch_ts = alloc_column(sizeof(uint8_t), capacity, numa_node);
    cols->flags = alloc_column(sizeof(uint16_t), capacity, numa_node);

    if (!cols->aol || !cols->epoch_ts || !cols->flags) {
        goto fail;
    }

    /* Allocate index mappings */
    cols->pfn_to_idx = alloc_column(sizeof(uint64_t), capacity, numa_node);
    cols->idx_to_pfn = alloc_column(sizeof(uint64_t), capacity, numa_node);

    if (!cols->pfn_to_idx || !cols->idx_to_pfn) {
        goto fail;
    }

    /* Initialize PFN mapping to invalid */
    memset(cols->pfn_to_idx, 0xFF, capacity * sizeof(uint64_t));

    cols->capacity = capacity;
    cols->used = 0;
    cols->numa_node = numa_node;
    cols->hbm_size = calc_columns_size(capacity);
    cols->is_hbm_pinned = (numa_node >= 0);

    CMAP_LOG_INFO("Columns initialized: capacity=%zu, numa_node=%d, size=%zu MB",
                  capacity, numa_node, cols->hbm_size / (1024 * 1024));

    return CMAP_OK;

fail:
    cmap_columns_destroy(cols);
    return CMAP_ERR_OUT_OF_MEMORY;
}

/*
 * Destroy column buffers
 */
void cmap_columns_destroy(cmap_columns_t *cols)
{
    if (!cols) return;

    size_t count_size = CMAP_ALIGN_UP(cols->capacity * sizeof(uint32_t), COLUMN_ALIGNMENT);
    size_t u8_size = CMAP_ALIGN_UP(cols->capacity * sizeof(uint8_t), COLUMN_ALIGNMENT);
    size_t u16_size = CMAP_ALIGN_UP(cols->capacity * sizeof(uint16_t), COLUMN_ALIGNMENT);
    size_t u64_size = CMAP_ALIGN_UP(cols->capacity * sizeof(uint64_t), COLUMN_ALIGNMENT);

    if (cols->numa_node >= 0) {
        if (cols->count) cmap_numa_free(cols->count, count_size);
        if (cols->idle) cmap_numa_free(cols->idle, count_size);
        if (cols->tier) cmap_numa_free(cols->tier, u8_size);
        if (cols->aol) cmap_numa_free(cols->aol, count_size);
        if (cols->epoch_ts) cmap_numa_free(cols->epoch_ts, u8_size);
        if (cols->flags) cmap_numa_free(cols->flags, u16_size);
        if (cols->pfn_to_idx) cmap_numa_free(cols->pfn_to_idx, u64_size);
        if (cols->idx_to_pfn) cmap_numa_free(cols->idx_to_pfn, u64_size);
    } else {
        free(cols->count);
        free(cols->idle);
        free(cols->tier);
        free(cols->aol);
        free(cols->epoch_ts);
        free(cols->flags);
        free(cols->pfn_to_idx);
        free(cols->idx_to_pfn);
    }

    memset(cols, 0, sizeof(*cols));
}

/*
 * Grow column capacity
 *
 * Note: This is expensive - avoid frequent resizing
 */
cmap_error_t cmap_columns_grow(cmap_columns_t *cols, size_t new_capacity)
{
    cmap_columns_t new_cols;
    cmap_error_t err;

    if (!cols) {
        return CMAP_ERR_NULL_PTR;
    }

    if (new_capacity <= cols->capacity) {
        return CMAP_OK;  /* No-op */
    }

    /* Allocate new columns */
    err = cmap_columns_init(&new_cols, new_capacity, cols->numa_node);
    if (err != CMAP_OK) {
        return err;
    }

    /* Copy existing data */
    memcpy(new_cols.count, cols->count, cols->used * sizeof(uint32_t));
    memcpy(new_cols.idle, cols->idle, cols->used * sizeof(uint32_t));
    memcpy(new_cols.tier, cols->tier, cols->used * sizeof(uint8_t));
    memcpy(new_cols.aol, cols->aol, cols->used * sizeof(uint32_t));
    memcpy(new_cols.epoch_ts, cols->epoch_ts, cols->used * sizeof(uint8_t));
    memcpy(new_cols.flags, cols->flags, cols->used * sizeof(uint16_t));
    memcpy(new_cols.idx_to_pfn, cols->idx_to_pfn, cols->used * sizeof(uint64_t));

    /* Rebuild PFN index */
    memset(new_cols.pfn_to_idx, 0xFF, new_capacity * sizeof(uint64_t));
    for (size_t i = 0; i < cols->used; i++) {
        uint64_t pfn = cols->idx_to_pfn[i];
        if (pfn != (uint64_t)-1) {
            /* Simple modulo hash for now - could use better hash */
            size_t hash_idx = pfn % new_capacity;
            /* Linear probing */
            while (new_cols.pfn_to_idx[hash_idx] != (uint64_t)-1) {
                hash_idx = (hash_idx + 1) % new_capacity;
            }
            new_cols.pfn_to_idx[hash_idx] = i;
        }
    }

    new_cols.used = cols->used;

    /* Destroy old columns */
    cmap_columns_destroy(cols);

    /* Move new to old */
    *cols = new_cols;

    CMAP_LOG_INFO("Columns grown to capacity=%zu", new_capacity);

    return CMAP_OK;
}

/*
 * Hash function for PFN lookup
 */
static inline size_t pfn_hash(uint64_t pfn, size_t capacity)
{
    /* Simple hash - multiply by golden ratio and take modulo */
    return (size_t)((pfn * 0x9E3779B97F4A7C15ULL) % capacity);
}

/*
 * Lookup index for a PFN
 *
 * @param cols  Column structure
 * @param pfn   Page Frame Number to find
 * @param idx   Output: index if found
 * @return      CMAP_OK if found, CMAP_ERR_PFN_NOT_FOUND otherwise
 */
cmap_error_t cmap_columns_lookup(cmap_columns_t *cols, uint64_t pfn, size_t *idx)
{
    size_t hash_idx;
    size_t start_idx;
    size_t probes = 0;

    if (!cols || !idx) {
        return CMAP_ERR_NULL_PTR;
    }

    hash_idx = pfn_hash(pfn, cols->capacity);
    start_idx = hash_idx;

    /* Linear probing */
    do {
        size_t stored_idx = cols->pfn_to_idx[hash_idx];

        if (stored_idx == (uint64_t)-1) {
            /* Empty slot - PFN not found */
            return CMAP_ERR_PFN_NOT_FOUND;
        }

        if (cols->idx_to_pfn[stored_idx] == pfn) {
            /* Found */
            *idx = stored_idx;
            return CMAP_OK;
        }

        hash_idx = (hash_idx + 1) % cols->capacity;
        probes++;
    } while (hash_idx != start_idx && probes < cols->capacity);

    return CMAP_ERR_PFN_NOT_FOUND;
}

/*
 * Insert a new PFN or get existing index
 *
 * @param cols      Column structure
 * @param pfn       Page Frame Number
 * @param idx       Output: index (new or existing)
 * @param created   Output: true if newly created
 * @return          CMAP_OK on success, error code on failure
 */
cmap_error_t cmap_columns_insert(cmap_columns_t *cols, uint64_t pfn,
                                  size_t *idx, bool *created)
{
    size_t hash_idx;
    size_t new_idx;
    cmap_error_t err;

    if (!cols || !idx) {
        return CMAP_ERR_NULL_PTR;
    }

    /* Check if already exists */
    err = cmap_columns_lookup(cols, pfn, idx);
    if (err == CMAP_OK) {
        if (created) *created = false;
        return CMAP_OK;
    }

    /* Need to insert - check capacity */
    if (cols->used >= cols->capacity * 3 / 4) {
        /* 75% load factor - grow */
        err = cmap_columns_grow(cols, cols->capacity * GROWTH_FACTOR);
        if (err != CMAP_OK) {
            return err;
        }
    }

    /* Find empty slot in hash table */
    hash_idx = pfn_hash(pfn, cols->capacity);
    while (cols->pfn_to_idx[hash_idx] != (uint64_t)-1) {
        hash_idx = (hash_idx + 1) % cols->capacity;
    }

    /* Allocate new data slot */
    new_idx = cols->used++;

    /* Initialize data */
    cols->count[new_idx] = 0;
    cols->idle[new_idx] = 0;
    cols->tier[new_idx] = CMAP_TIER_DDR;  /* Default tier */
    cols->aol[new_idx] = 0;
    cols->epoch_ts[new_idx] = 0;
    cols->flags[new_idx] = 0;

    /* Set up mappings */
    cols->idx_to_pfn[new_idx] = pfn;
    cols->pfn_to_idx[hash_idx] = new_idx;

    *idx = new_idx;
    if (created) *created = true;

    return CMAP_OK;
}

/*
 * Update page metadata
 */
cmap_error_t cmap_columns_update(cmap_columns_t *cols, size_t idx,
                                  uint32_t count_delta, bool reset_idle)
{
    if (!cols || idx >= cols->used) {
        return CMAP_ERR_INVALID_INDEX;
    }

    cols->count[idx] += count_delta;

    if (reset_idle) {
        cols->idle[idx] = 0;
    }

    return CMAP_OK;
}

/*
 * Increment idle time for all pages (epoch tick)
 *
 * This is called every epoch to track how long pages have been idle.
 * Optimized with SIMD when available.
 */
void cmap_columns_increment_idle(cmap_columns_t *cols)
{
    if (!cols || cols->used == 0) return;

#ifdef CMAP_HAVE_AVX512
    /* AVX-512 vectorized increment */
    size_t i = 0;
    size_t vec_end = cols->used & ~15UL;  /* Round down to 16 */

    for (; i < vec_end; i += 16) {
        __m512i v = _mm512_loadu_si512(&cols->idle[i]);
        __m512i one = _mm512_set1_epi32(1);
        v = _mm512_add_epi32(v, one);
        _mm512_storeu_si512(&cols->idle[i], v);
    }

    /* Scalar remainder */
    for (; i < cols->used; i++) {
        cols->idle[i]++;
    }
#else
    /* Scalar fallback */
    for (size_t i = 0; i < cols->used; i++) {
        cols->idle[i]++;
    }
#endif
}

/*
 * Apply decay to access counts (epoch tick)
 *
 * count = count * decay_factor
 */
void cmap_columns_apply_decay(cmap_columns_t *cols, float decay_factor)
{
    if (!cols || cols->used == 0) return;

    /* Scalar implementation - can be vectorized later */
    for (size_t i = 0; i < cols->used; i++) {
        cols->count[i] = (uint32_t)(cols->count[i] * decay_factor);
    }
}

/*
 * Get column statistics
 */
void cmap_columns_stats(const cmap_columns_t *cols,
                        size_t *num_tracked,
                        size_t *num_hot,
                        size_t *num_cold,
                        uint32_t hot_threshold,
                        uint32_t cold_idle_threshold)
{
    size_t hot = 0, cold = 0;

    if (!cols) {
        if (num_tracked) *num_tracked = 0;
        if (num_hot) *num_hot = 0;
        if (num_cold) *num_cold = 0;
        return;
    }

    for (size_t i = 0; i < cols->used; i++) {
        if (cols->count[i] >= hot_threshold) {
            hot++;
        }
        if (cols->idle[i] >= cold_idle_threshold) {
            cold++;
        }
    }

    if (num_tracked) *num_tracked = cols->used;
    if (num_hot) *num_hot = hot;
    if (num_cold) *num_cold = cold;
}

/*
 * Clear all data (reset to empty)
 */
void cmap_columns_clear(cmap_columns_t *cols)
{
    if (!cols) return;

    memset(cols->count, 0, cols->capacity * sizeof(uint32_t));
    memset(cols->idle, 0, cols->capacity * sizeof(uint32_t));
    memset(cols->tier, 0, cols->capacity * sizeof(uint8_t));
    memset(cols->aol, 0, cols->capacity * sizeof(uint32_t));
    memset(cols->epoch_ts, 0, cols->capacity * sizeof(uint8_t));
    memset(cols->flags, 0, cols->capacity * sizeof(uint16_t));
    memset(cols->pfn_to_idx, 0xFF, cols->capacity * sizeof(uint64_t));
    memset(cols->idx_to_pfn, 0, cols->capacity * sizeof(uint64_t));

    cols->used = 0;
}
