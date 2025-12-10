/*
 * CMAP - Merge engine
 *
 * Merges incoming access counts into the columnar store.
 * Supports batch merging with SIMD optimization.
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cmap/cmap.h"

/* External SIMD merge functions */
extern void cmap_merge_add_simd(uint32_t *dst, const uint32_t *src, size_t len);
extern void cmap_merge_max_simd(uint32_t *dst, const uint32_t *src, size_t len);

/*
 * Merge buffer for batching updates
 */
typedef struct cmap_merge_buffer {
    uint64_t *pfns;         /* PFNs to update */
    uint32_t *counts;       /* Count increments */
    size_t capacity;
    size_t used;
} cmap_merge_buffer_t;

/* Per-thread merge buffer */
static __thread cmap_merge_buffer_t *t_merge_buf = NULL;

/*
 * Initialize thread-local merge buffer
 */
cmap_error_t cmap_merge_init_thread(size_t buffer_size)
{
    if (t_merge_buf) {
        return CMAP_ERR_ALREADY_INIT;
    }

    t_merge_buf = calloc(1, sizeof(cmap_merge_buffer_t));
    if (!t_merge_buf) {
        return CMAP_ERR_OUT_OF_MEMORY;
    }

    t_merge_buf->pfns = malloc(buffer_size * sizeof(uint64_t));
    t_merge_buf->counts = malloc(buffer_size * sizeof(uint32_t));

    if (!t_merge_buf->pfns || !t_merge_buf->counts) {
        free(t_merge_buf->pfns);
        free(t_merge_buf->counts);
        free(t_merge_buf);
        t_merge_buf = NULL;
        return CMAP_ERR_OUT_OF_MEMORY;
    }

    t_merge_buf->capacity = buffer_size;
    t_merge_buf->used = 0;

    return CMAP_OK;
}

/*
 * Destroy thread-local merge buffer
 */
void cmap_merge_destroy_thread(void)
{
    if (t_merge_buf) {
        free(t_merge_buf->pfns);
        free(t_merge_buf->counts);
        free(t_merge_buf);
        t_merge_buf = NULL;
    }
}

/*
 * Flush merge buffer to columns
 */
static cmap_error_t flush_merge_buffer(cmap_columns_t *cols)
{
    if (!t_merge_buf || t_merge_buf->used == 0) {
        return CMAP_OK;
    }

    for (size_t i = 0; i < t_merge_buf->used; i++) {
        uint64_t pfn = t_merge_buf->pfns[i];
        uint32_t count = t_merge_buf->counts[i];

        /* Look up or insert PFN */
        size_t idx;
        cmap_error_t err = cmap_column_lookup(cols, pfn, &idx);

        if (err == CMAP_ERR_PFN_NOT_FOUND) {
            /* Insert new entry */
            err = cmap_column_insert(cols, pfn, &idx);
            if (err != CMAP_OK) {
                return err;
            }
        } else if (err != CMAP_OK) {
            return err;
        }

        /* Update count (saturating add) */
        uint64_t new_count = (uint64_t)cols->count[idx] + count;
        cols->count[idx] = (new_count > UINT32_MAX) ? UINT32_MAX : (uint32_t)new_count;

        /* Reset idle counter on access */
        cols->idle[idx] = 0;
    }

    t_merge_buf->used = 0;
    return CMAP_OK;
}

/*
 * Add a single access event to merge buffer
 */
cmap_error_t cmap_merge_add(cmap_columns_t *cols, uint64_t pfn, uint32_t count)
{
    if (!cols) {
        return CMAP_ERR_NULL_PTR;
    }

    /* If no thread buffer, merge directly */
    if (!t_merge_buf) {
        size_t idx;
        cmap_error_t err = cmap_column_lookup(cols, pfn, &idx);

        if (err == CMAP_ERR_PFN_NOT_FOUND) {
            err = cmap_column_insert(cols, pfn, &idx);
            if (err != CMAP_OK) {
                return err;
            }
        } else if (err != CMAP_OK) {
            return err;
        }

        uint64_t new_count = (uint64_t)cols->count[idx] + count;
        cols->count[idx] = (new_count > UINT32_MAX) ? UINT32_MAX : (uint32_t)new_count;
        cols->idle[idx] = 0;

        return CMAP_OK;
    }

    /* Buffer the update */
    if (t_merge_buf->used >= t_merge_buf->capacity) {
        cmap_error_t err = flush_merge_buffer(cols);
        if (err != CMAP_OK) {
            return err;
        }
    }

    t_merge_buf->pfns[t_merge_buf->used] = pfn;
    t_merge_buf->counts[t_merge_buf->used] = count;
    t_merge_buf->used++;

    return CMAP_OK;
}

/*
 * Merge a batch of events
 */
cmap_error_t cmap_merge_batch(cmap_columns_t *cols,
                               const cmap_event_t *events,
                               size_t num_events,
                               cmap_stats_t *stats)
{
    if (!cols || !events) {
        return CMAP_ERR_NULL_PTR;
    }

    cmap_error_t err;

    for (size_t i = 0; i < num_events; i++) {
        err = cmap_merge_add(cols, events[i].pfn, events[i].count);
        if (err != CMAP_OK) {
            /* Log error but continue */
            CMAP_LOG_WARN("Merge failed for PFN %lu: %s",
                          events[i].pfn, cmap_strerror(err));
        }
    }

    /* Flush any remaining buffered updates */
    if (t_merge_buf) {
        err = flush_merge_buffer(cols);
        if (err != CMAP_OK) {
            return err;
        }
    }

    if (stats) {
        stats->ingest_events += num_events;
    }

    return CMAP_OK;
}

/*
 * Merge sorted arrays (for combining partial results)
 *
 * Used when aggregating data from multiple sources or threads.
 */
cmap_error_t cmap_merge_sorted_arrays(uint64_t *pfns_dst, uint32_t *counts_dst, size_t *len_dst,
                                       const uint64_t *pfns_src, const uint32_t *counts_src, size_t len_src,
                                       size_t max_len)
{
    if (!pfns_dst || !counts_dst || !len_dst || !pfns_src || !counts_src) {
        return CMAP_ERR_NULL_PTR;
    }

    size_t dst_len = *len_dst;
    size_t i = 0, j = 0, k = 0;

    /* Temporary buffers for merge result */
    uint64_t *tmp_pfns = malloc(max_len * sizeof(uint64_t));
    uint32_t *tmp_counts = malloc(max_len * sizeof(uint32_t));

    if (!tmp_pfns || !tmp_counts) {
        free(tmp_pfns);
        free(tmp_counts);
        return CMAP_ERR_OUT_OF_MEMORY;
    }

    /* Merge sorted arrays */
    while (i < dst_len && j < len_src && k < max_len) {
        if (pfns_dst[i] < pfns_src[j]) {
            tmp_pfns[k] = pfns_dst[i];
            tmp_counts[k] = counts_dst[i];
            i++;
        } else if (pfns_dst[i] > pfns_src[j]) {
            tmp_pfns[k] = pfns_src[j];
            tmp_counts[k] = counts_src[j];
            j++;
        } else {
            /* Same PFN - combine counts */
            tmp_pfns[k] = pfns_dst[i];
            uint64_t sum = (uint64_t)counts_dst[i] + counts_src[j];
            tmp_counts[k] = (sum > UINT32_MAX) ? UINT32_MAX : (uint32_t)sum;
            i++;
            j++;
        }
        k++;
    }

    /* Copy remaining from dst */
    while (i < dst_len && k < max_len) {
        tmp_pfns[k] = pfns_dst[i];
        tmp_counts[k] = counts_dst[i];
        i++;
        k++;
    }

    /* Copy remaining from src */
    while (j < len_src && k < max_len) {
        tmp_pfns[k] = pfns_src[j];
        tmp_counts[k] = counts_src[j];
        j++;
        k++;
    }

    /* Copy result back */
    memcpy(pfns_dst, tmp_pfns, k * sizeof(uint64_t));
    memcpy(counts_dst, tmp_counts, k * sizeof(uint32_t));
    *len_dst = k;

    free(tmp_pfns);
    free(tmp_counts);

    return CMAP_OK;
}

/*
 * Apply epoch transition
 *
 * Called at the end of each epoch to:
 * - Increment idle counters for non-accessed pages
 * - Apply decay to access counts
 * - Reset per-epoch counters
 */
cmap_error_t cmap_merge_epoch_tick(cmap_columns_t *cols, const cmap_policy_t *policy)
{
    if (!cols) {
        return CMAP_ERR_NULL_PTR;
    }

    /* Increment idle counters */
    cmap_column_increment_idle(cols);

    /* Apply decay if enabled */
    if (policy && policy->enable_decay) {
        cmap_column_decay(cols, policy->count_decay_factor);
    }

    CMAP_LOG_DEBUG("Epoch tick: %zu pages tracked", cols->used);

    return CMAP_OK;
}

/*
 * Compact columns by removing cold/inactive pages
 *
 * Pages with idle > threshold are candidates for removal
 * to keep the active set small.
 */
cmap_error_t cmap_merge_compact(cmap_columns_t *cols, uint32_t idle_threshold)
{
    if (!cols) {
        return CMAP_ERR_NULL_PTR;
    }

    size_t removed = 0;
    size_t write_idx = 0;

    for (size_t read_idx = 0; read_idx < cols->used; read_idx++) {
        if (cols->idle[read_idx] < idle_threshold) {
            /* Keep this entry */
            if (write_idx != read_idx) {
                cols->count[write_idx] = cols->count[read_idx];
                cols->idle[write_idx] = cols->idle[read_idx];
                cols->tier[write_idx] = cols->tier[read_idx];

                if (cols->aol) {
                    cols->aol[write_idx] = cols->aol[read_idx];
                }
                if (cols->flags) {
                    cols->flags[write_idx] = cols->flags[read_idx];
                }

                /* Update index mapping */
                uint64_t pfn = cols->idx_to_pfn[read_idx];
                cols->idx_to_pfn[write_idx] = pfn;

                /* Update hash table (simplified - actual impl needs proper rehash) */
                cols->pfn_to_idx[pfn % cols->capacity] = write_idx;
            }
            write_idx++;
        } else {
            removed++;
        }
    }

    cols->used = write_idx;

    CMAP_LOG_DEBUG("Compact: removed %zu inactive pages, %zu remaining",
                   removed, cols->used);

    return CMAP_OK;
}
