/*
 * CMAP - Data ingestion module
 *
 * Handles ingestion of access events from various sources:
 * - DAMON region samples
 * - Page fault events (eBPF)
 * - PEBS LLC miss samples
 * - PML write tracking (VM)
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cmap/cmap.h"

/* Forward declarations from context.c */
extern cmap_columns_t *cmap_ctx_get_columns(cmap_ctx_t *ctx);
extern cmap_stats_t *cmap_ctx_get_stats(cmap_ctx_t *ctx);
extern void cmap_ctx_wrlock_columns(cmap_ctx_t *ctx);
extern void cmap_ctx_unlock_columns(cmap_ctx_t *ctx);
extern void cmap_ctx_lock_stats(cmap_ctx_t *ctx);
extern void cmap_ctx_unlock_stats(cmap_ctx_t *ctx);

/* Forward declarations from column.c */
extern cmap_error_t cmap_columns_insert(cmap_columns_t *cols, uint64_t pfn,
                                         size_t *idx, bool *created);
extern cmap_error_t cmap_columns_update(cmap_columns_t *cols, size_t idx,
                                         uint32_t count_delta, bool reset_idle);

/*
 * Process a single event
 */
static cmap_error_t process_event(cmap_columns_t *cols,
                                   const cmap_event_t *event)
{
    size_t idx;
    bool created;
    cmap_error_t err;

    /* Insert or find the PFN */
    err = cmap_columns_insert(cols, event->pfn, &idx, &created);
    if (err != CMAP_OK) {
        return err;
    }

    /* Update count and reset idle */
    uint32_t count_delta = event->count > 0 ? event->count : 1;
    err = cmap_columns_update(cols, idx, count_delta, true);

    return err;
}

/*
 * Ingest a single event
 */
cmap_error_t cmap_ingest_event(cmap_ctx_t *ctx,
                                cmap_src_t src,
                                const cmap_event_t *event)
{
    cmap_columns_t *cols;
    cmap_stats_t *stats;
    cmap_error_t err;

    if (!ctx || !event) {
        return CMAP_ERR_NULL_PTR;
    }

    if (src == CMAP_SRC_NONE || src >= CMAP_SRC_MAX) {
        return CMAP_ERR_INVALID_SOURCE;
    }

    cols = cmap_ctx_get_columns(ctx);
    stats = cmap_ctx_get_stats(ctx);

    cmap_ctx_wrlock_columns(ctx);
    err = process_event(cols, event);
    cmap_ctx_unlock_columns(ctx);

    if (err == CMAP_OK) {
        cmap_ctx_lock_stats(ctx);
        stats->ingest_events++;
        stats->ingest_bytes += sizeof(cmap_event_t);
        cmap_ctx_unlock_stats(ctx);
    }

    return err;
}

/*
 * Ingest a batch of events
 *
 * Returns number of events successfully processed, or negative error.
 */
int cmap_ingest_batch(cmap_ctx_t *ctx,
                      cmap_src_t src,
                      const cmap_event_t *events,
                      size_t count)
{
    cmap_columns_t *cols;
    cmap_stats_t *stats;
    size_t processed = 0;
    size_t i;

    if (!ctx || !events) {
        return CMAP_ERR_NULL_PTR;
    }

    if (count == 0) {
        return 0;
    }

    if (src == CMAP_SRC_NONE || src >= CMAP_SRC_MAX) {
        return CMAP_ERR_INVALID_SOURCE;
    }

    cols = cmap_ctx_get_columns(ctx);
    stats = cmap_ctx_get_stats(ctx);

    /* Lock once for the whole batch */
    cmap_ctx_wrlock_columns(ctx);

    for (i = 0; i < count; i++) {
        cmap_error_t err = process_event(cols, &events[i]);
        if (err == CMAP_OK) {
            processed++;
        } else {
            CMAP_LOG_DEBUG("Failed to process event %zu: %s",
                           i, cmap_strerror(err));
        }
    }

    cmap_ctx_unlock_columns(ctx);

    /* Update stats */
    cmap_ctx_lock_stats(ctx);
    stats->ingest_events += processed;
    stats->ingest_bytes += processed * sizeof(cmap_event_t);
    cmap_ctx_unlock_stats(ctx);

    CMAP_LOG_DEBUG("Ingested %zu/%zu events from source %d",
                   processed, count, src);

    return (int)processed;
}

/*
 * Parse and ingest DAMON-format data
 *
 * DAMON provides region-level access counts. We expand these
 * to page-level entries.
 *
 * Expected format: start_addr, end_addr, nr_accesses per line
 */
static cmap_error_t ingest_damon_data(cmap_ctx_t *ctx,
                                       const char *buf,
                                       size_t len)
{
    cmap_columns_t *cols;
    const char *p = buf;
    const char *end = buf + len;
    size_t events_processed = 0;

    cols = cmap_ctx_get_columns(ctx);

    cmap_ctx_wrlock_columns(ctx);

    while (p < end) {
        uint64_t start, region_end;
        uint32_t nr_accesses;
        int n;

        /* Parse line: start end nr_accesses */
        n = sscanf(p, "%lx %lx %u", &start, &region_end, &nr_accesses);
        if (n != 3) {
            /* Skip to next line */
            while (p < end && *p != '\n') p++;
            if (p < end) p++;
            continue;
        }

        /* Convert addresses to PFNs and process */
        uint64_t start_pfn = start >> CMAP_PAGE_SHIFT;
        uint64_t end_pfn = region_end >> CMAP_PAGE_SHIFT;

        /* For large regions, sample instead of processing all pages */
        uint64_t num_pages = end_pfn - start_pfn;
        uint64_t step = 1;

        if (num_pages > 1000) {
            /* Sample 1000 pages from the region */
            step = num_pages / 1000;
        }

        for (uint64_t pfn = start_pfn; pfn < end_pfn; pfn += step) {
            size_t idx;
            bool created;

            cmap_error_t err = cmap_columns_insert(cols, pfn, &idx, &created);
            if (err == CMAP_OK) {
                cmap_columns_update(cols, idx, nr_accesses, true);
                events_processed++;
            }
        }

        /* Move to next line */
        while (p < end && *p != '\n') p++;
        if (p < end) p++;
    }

    cmap_ctx_unlock_columns(ctx);

    CMAP_LOG_DEBUG("DAMON ingest: processed %zu page entries", events_processed);

    return CMAP_OK;
}

/*
 * Parse and ingest PEBS-format data
 *
 * Expected format: virtual_addr, latency, cpu per sample
 */
static cmap_error_t ingest_pebs_data(cmap_ctx_t *ctx,
                                      const char *buf,
                                      size_t len)
{
    cmap_columns_t *cols;
    const char *p = buf;
    const char *end = buf + len;
    size_t events_processed = 0;

    cols = cmap_ctx_get_columns(ctx);

    cmap_ctx_wrlock_columns(ctx);

    while (p < end) {
        uint64_t vaddr;
        uint32_t latency;
        int n;

        n = sscanf(p, "%lx %u", &vaddr, &latency);
        if (n >= 1) {
            uint64_t pfn = vaddr >> CMAP_PAGE_SHIFT;
            size_t idx;
            bool created;

            cmap_error_t err = cmap_columns_insert(cols, pfn, &idx, &created);
            if (err == CMAP_OK) {
                cmap_columns_update(cols, idx, 1, true);

                /* Update AOL if latency provided */
                if (n >= 2 && cols->aol) {
                    /* Exponential moving average for AOL */
                    uint32_t old_aol = cols->aol[idx];
                    cols->aol[idx] = (old_aol * 7 + latency) / 8;
                }

                events_processed++;
            }
        }

        /* Move to next line */
        while (p < end && *p != '\n') p++;
        if (p < end) p++;
    }

    cmap_ctx_unlock_columns(ctx);

    CMAP_LOG_DEBUG("PEBS ingest: processed %zu samples", events_processed);

    return CMAP_OK;
}

/*
 * Ingest raw buffer (source-specific format)
 */
cmap_error_t cmap_ingest_raw(cmap_ctx_t *ctx,
                              cmap_src_t src,
                              const void *buf,
                              size_t len)
{
    cmap_stats_t *stats;
    cmap_error_t err;

    if (!ctx || !buf) {
        return CMAP_ERR_NULL_PTR;
    }

    if (len == 0) {
        return CMAP_OK;
    }

    switch (src) {
        case CMAP_SRC_DAMON:
            err = ingest_damon_data(ctx, buf, len);
            break;

        case CMAP_SRC_PEBS:
            err = ingest_pebs_data(ctx, buf, len);
            break;

        case CMAP_SRC_A_BIT:
        case CMAP_SRC_PAGE_FAULT:
        case CMAP_SRC_PML:
            /* These should use binary event format */
            if (len % sizeof(cmap_event_t) == 0) {
                int n = cmap_ingest_batch(ctx, src,
                                          (const cmap_event_t *)buf,
                                          len / sizeof(cmap_event_t));
                err = (n >= 0) ? CMAP_OK : (cmap_error_t)n;
            } else {
                err = CMAP_ERR_INVALID_ARG;
            }
            break;

        default:
            err = CMAP_ERR_INVALID_SOURCE;
    }

    if (err == CMAP_OK) {
        stats = cmap_ctx_get_stats(ctx);
        cmap_ctx_lock_stats(ctx);
        stats->ingest_bytes += len;
        cmap_ctx_unlock_stats(ctx);
    }

    return err;
}

/*
 * Create events from a list of PFNs
 *
 * Utility function to convert PFN arrays to events.
 */
size_t cmap_create_events_from_pfns(const uint64_t *pfns,
                                     size_t count,
                                     cmap_src_t src,
                                     cmap_event_t *events,
                                     size_t max_events)
{
    size_t n = CMAP_MIN(count, max_events);
    uint64_t now = 0;
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        now = ts.tv_sec * 1000000000ULL + ts.tv_nsec;
    }

    for (size_t i = 0; i < n; i++) {
        events[i].timestamp_ns = now;
        events[i].pfn = pfns[i];
        events[i].pid = 0;
        events[i].count = 1;
        events[i].event_type = (uint8_t)src;
        events[i].flags = 0;
    }

    return n;
}

/*
 * Get page metadata (query interface)
 */
cmap_error_t cmap_page_get(cmap_ctx_t *ctx,
                            uint64_t pfn,
                            uint32_t *count,
                            uint32_t *idle,
                            cmap_tier_t *tier)
{
    cmap_columns_t *cols;
    size_t idx;
    cmap_error_t err;

    if (!ctx) {
        return CMAP_ERR_NULL_PTR;
    }

    cols = cmap_ctx_get_columns(ctx);

    /* Lookup PFN */
    extern cmap_error_t cmap_columns_lookup(cmap_columns_t *cols,
                                             uint64_t pfn, size_t *idx);

    cmap_ctx_wrlock_columns(ctx);  /* Use write lock for consistency */
    err = cmap_columns_lookup(cols, pfn, &idx);

    if (err == CMAP_OK) {
        if (count) *count = cols->count[idx];
        if (idle) *idle = cols->idle[idx];
        if (tier) *tier = (cmap_tier_t)cols->tier[idx];
    }

    cmap_ctx_unlock_columns(ctx);

    return err;
}
