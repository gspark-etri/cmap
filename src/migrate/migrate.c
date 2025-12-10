/*
 * CMAP - Migration module
 *
 * Handles page migration between memory tiers.
 * Uses move_pages() syscall with optional DSA acceleration.
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <numaif.h>
#include <time.h>

#include "cmap/cmap.h"

/* Forward declarations */
extern cmap_columns_t *cmap_ctx_get_columns(cmap_ctx_t *ctx);
extern cmap_stats_t *cmap_ctx_get_stats(cmap_ctx_t *ctx);
extern void cmap_ctx_wrlock_columns(cmap_ctx_t *ctx);
extern void cmap_ctx_unlock_columns(cmap_ctx_t *ctx);
extern void cmap_ctx_lock_stats(cmap_ctx_t *ctx);
extern void cmap_ctx_unlock_stats(cmap_ctx_t *ctx);
extern cmap_error_t cmap_policy_get(cmap_ctx_t *ctx, cmap_policy_t *policy);
extern void cmap_numa_info(cmap_ctx_t *ctx, int *hbm_node, int *ddr_nodes, int *num_ddr);

/*
 * Rate limiter state
 */
typedef struct {
    uint64_t window_start_ns;
    uint64_t bytes_in_window;
    uint64_t rate_limit_bps;
    uint64_t window_ns;
} rate_limiter_t;

static rate_limiter_t g_rate_limiter = {0};

/*
 * Get current time in nanoseconds
 */
static uint64_t get_time_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}

/*
 * Initialize rate limiter
 */
static void rate_limiter_init(rate_limiter_t *rl, uint64_t rate_bps)
{
    rl->window_start_ns = get_time_ns();
    rl->bytes_in_window = 0;
    rl->rate_limit_bps = rate_bps;
    rl->window_ns = 100000000ULL;  /* 100ms window */
}

/*
 * Check if migration is allowed by rate limiter
 *
 * Returns number of bytes allowed (may be less than requested)
 */
static size_t rate_limiter_acquire(rate_limiter_t *rl, size_t bytes_requested)
{
    uint64_t now = get_time_ns();
    uint64_t elapsed = now - rl->window_start_ns;

    /* Reset window if expired */
    if (elapsed >= rl->window_ns) {
        rl->window_start_ns = now;
        rl->bytes_in_window = 0;
        elapsed = 0;
    }

    /* Calculate allowed bytes in current window */
    uint64_t window_budget = (rl->rate_limit_bps * rl->window_ns) / 1000000000ULL;
    uint64_t remaining = 0;

    if (window_budget > rl->bytes_in_window) {
        remaining = window_budget - rl->bytes_in_window;
    }

    size_t allowed = CMAP_MIN(bytes_requested, remaining);

    if (allowed > 0) {
        rl->bytes_in_window += allowed;
    }

    return allowed;
}

/*
 * Migrate pages using move_pages() syscall
 *
 * @param pfns      Array of page frame numbers
 * @param count     Number of pages
 * @param dest_node Destination NUMA node
 * @param status    Output array for per-page status
 * @return          Number of pages successfully migrated, or negative error
 */
static int migrate_pages_kernel(const uint64_t *pfns, size_t count,
                                 int dest_node, int *status)
{
    void **pages;
    int *nodes;
    int ret;
    size_t success = 0;

    if (count == 0) {
        return 0;
    }

    /* Allocate arrays for move_pages */
    pages = malloc(count * sizeof(void *));
    nodes = malloc(count * sizeof(int));

    if (!pages || !nodes) {
        free(pages);
        free(nodes);
        return CMAP_ERR_OUT_OF_MEMORY;
    }

    /* Convert PFNs to virtual addresses and set destination nodes */
    for (size_t i = 0; i < count; i++) {
        pages[i] = CMAP_PFN_TO_ADDR(pfns[i]);
        nodes[i] = dest_node;
    }

    /* Call move_pages */
    ret = syscall(SYS_move_pages, 0, count, pages, nodes, status, MPOL_MF_MOVE);

    if (ret < 0) {
        CMAP_LOG_WARN("move_pages failed: %s", strerror(errno));
        free(pages);
        free(nodes);
        return CMAP_ERR_MOVE_PAGES_FAIL;
    }

    /* Count successes */
    for (size_t i = 0; i < count; i++) {
        if (status[i] >= 0 || status[i] == -ENOENT) {
            /* Success or page not present (which is ok) */
            success++;
        } else {
            CMAP_LOG_DEBUG("Page %zu (pfn=%lx) migration failed: %d",
                           i, pfns[i], status[i]);
        }
    }

    free(pages);
    free(nodes);

    return (int)success;
}

/*
 * Get destination node for tier
 */
static int get_node_for_tier(cmap_ctx_t *ctx, cmap_tier_t tier)
{
    int hbm_node;
    int ddr_nodes[CMAP_MAX_NUMA_NODES];
    int num_ddr;

    cmap_numa_info(ctx, &hbm_node, ddr_nodes, &num_ddr);

    switch (tier) {
        case CMAP_TIER_HBM:
            return hbm_node;

        case CMAP_TIER_DDR:
            return (num_ddr > 0) ? ddr_nodes[0] : -1;

        case CMAP_TIER_CXL:
            /* TODO: CXL node detection */
            return -1;

        default:
            return -1;
    }
}

/*
 * Update column metadata after migration
 */
static void update_tier_metadata(cmap_ctx_t *ctx,
                                  const uint64_t *pfns,
                                  size_t count,
                                  cmap_tier_t new_tier)
{
    cmap_columns_t *cols = cmap_ctx_get_columns(ctx);

    extern cmap_error_t cmap_columns_lookup(cmap_columns_t *cols,
                                             uint64_t pfn, size_t *idx);

    cmap_ctx_wrlock_columns(ctx);

    for (size_t i = 0; i < count; i++) {
        size_t idx;
        if (cmap_columns_lookup(cols, pfns[i], &idx) == CMAP_OK) {
            cols->tier[idx] = (uint8_t)new_tier;
        }
    }

    cmap_ctx_unlock_columns(ctx);
}

/*
 * Migrate pages from bitset
 */
int cmap_migrate(cmap_ctx_t *ctx,
                 const cmap_bitset_t *pages,
                 cmap_tier_t src_tier,
                 cmap_tier_t dst_tier)
{
    cmap_columns_t *cols;
    cmap_stats_t *stats;
    cmap_policy_t policy;
    uint64_t *pfns = NULL;
    int *status = NULL;
    size_t batch_count;
    int dest_node;
    int total_migrated = 0;
    uint64_t start_time;

    if (!ctx || !pages) {
        return CMAP_ERR_NULL_PTR;
    }

    if (!pages->bits || pages->num_set == 0) {
        return 0;  /* Nothing to migrate */
    }

    /* Get destination node */
    dest_node = get_node_for_tier(ctx, dst_tier);
    if (dest_node < 0) {
        CMAP_LOG_WARN("No valid node for tier %d", dst_tier);
        return CMAP_ERR_INVALID_NODE;
    }

    /* Get policy */
    cmap_policy_get(ctx, &policy);

    /* Initialize rate limiter if needed */
    if (g_rate_limiter.rate_limit_bps == 0) {
        rate_limiter_init(&g_rate_limiter, policy.rate_limit_bytes_per_sec);
    }

    cols = cmap_ctx_get_columns(ctx);
    stats = cmap_ctx_get_stats(ctx);

    /* Allocate batch buffers */
    batch_count = CMAP_MIN(pages->num_set, policy.batch_size);
    pfns = malloc(batch_count * sizeof(uint64_t));
    status = malloc(batch_count * sizeof(int));

    if (!pfns || !status) {
        free(pfns);
        free(status);
        return CMAP_ERR_OUT_OF_MEMORY;
    }

    start_time = get_time_ns();

    /* Iterate through bitset and migrate in batches */
    size_t pos = 0;
    int idx;
    size_t batch_idx = 0;

    while ((idx = cmap_bitset_next(pages, &pos)) >= 0) {
        /* Get PFN for this index */
        cmap_ctx_wrlock_columns(ctx);
        uint64_t pfn = cols->idx_to_pfn[idx];
        cmap_ctx_unlock_columns(ctx);

        if (pfn == (uint64_t)-1) {
            continue;
        }

        /* Check rate limit */
        size_t allowed = rate_limiter_acquire(&g_rate_limiter, CMAP_PAGE_SIZE);
        if (allowed == 0) {
            /* Rate limited - stop for now */
            CMAP_LOG_DEBUG("Migration rate limited");
            break;
        }

        pfns[batch_idx++] = pfn;

        /* Execute batch when full */
        if (batch_idx >= batch_count) {
            int migrated = migrate_pages_kernel(pfns, batch_idx, dest_node, status);

            if (migrated > 0) {
                update_tier_metadata(ctx, pfns, batch_idx, dst_tier);
                total_migrated += migrated;

                /* Update stats */
                cmap_ctx_lock_stats(ctx);
                stats->migrations_bytes += migrated * CMAP_PAGE_SIZE;
                if (dst_tier < src_tier) {
                    stats->promotions_total += migrated;
                } else {
                    stats->demotions_total += migrated;
                }
                stats->migrate_batches++;
                cmap_ctx_unlock_stats(ctx);
            }

            batch_idx = 0;
        }
    }

    /* Process remaining pages in last batch */
    if (batch_idx > 0) {
        int migrated = migrate_pages_kernel(pfns, batch_idx, dest_node, status);

        if (migrated > 0) {
            update_tier_metadata(ctx, pfns, batch_idx, dst_tier);
            total_migrated += migrated;

            cmap_ctx_lock_stats(ctx);
            stats->migrations_bytes += migrated * CMAP_PAGE_SIZE;
            if (dst_tier < src_tier) {
                stats->promotions_total += migrated;
            } else {
                stats->demotions_total += migrated;
            }
            stats->migrate_batches++;
            cmap_ctx_unlock_stats(ctx);
        }
    }

    /* Update timing stats */
    uint64_t elapsed = get_time_ns() - start_time;
    cmap_ctx_lock_stats(ctx);
    stats->migrate_time_us += elapsed / 1000;
    cmap_ctx_unlock_stats(ctx);

    free(pfns);
    free(status);

    CMAP_LOG_INFO("Migrated %d pages from tier %d to tier %d (node %d)",
                  total_migrated, src_tier, dst_tier, dest_node);

    return total_migrated;
}

/*
 * Convenience: promote pages to faster tier
 */
int cmap_promote(cmap_ctx_t *ctx, const cmap_bitset_t *pages)
{
    int hbm_node;
    cmap_numa_info(ctx, &hbm_node, NULL, NULL);

    if (hbm_node >= 0) {
        /* Promote to HBM */
        return cmap_migrate(ctx, pages, CMAP_TIER_DDR, CMAP_TIER_HBM);
    } else {
        /* No HBM - can't promote */
        return 0;
    }
}

/*
 * Convenience: demote pages to slower tier
 */
int cmap_demote(cmap_ctx_t *ctx, const cmap_bitset_t *pages)
{
    return cmap_migrate(ctx, pages, CMAP_TIER_HBM, CMAP_TIER_DDR);
}
