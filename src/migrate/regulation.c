/*
 * CMAP - Migration rate regulation
 *
 * Implements Alto-style migration regulation to prevent thrashing.
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <pthread.h>

#include "cmap/cmap.h"

/*
 * Migration regulator state
 */
typedef struct cmap_regulator {
    /* Rate limiting */
    uint64_t max_rate_bps;          /* Maximum bytes per second */
    uint64_t current_rate_bps;      /* Current effective rate */

    /* Sliding window tracking */
    uint64_t window_start_ns;
    uint64_t window_bytes;
    uint64_t window_duration_ns;

    /* Benefit tracking (Alto-style) */
    uint64_t migrations_total;
    uint64_t benefit_score;         /* Accumulated benefit */

    /* Thrashing detection */
    uint64_t recent_promotions;
    uint64_t recent_demotions;
    uint64_t thrash_count;          /* Pages promoted then demoted quickly */

    pthread_mutex_t lock;
} cmap_regulator_t;

/* Global regulator instance */
static cmap_regulator_t *g_regulator = NULL;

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
 * Initialize regulator
 */
cmap_error_t cmap_regulator_init(uint64_t max_rate_bps)
{
    if (g_regulator) {
        return CMAP_ERR_ALREADY_INIT;
    }

    g_regulator = calloc(1, sizeof(cmap_regulator_t));
    if (!g_regulator) {
        return CMAP_ERR_OUT_OF_MEMORY;
    }

    g_regulator->max_rate_bps = max_rate_bps;
    g_regulator->current_rate_bps = max_rate_bps;
    g_regulator->window_start_ns = get_time_ns();
    g_regulator->window_duration_ns = 100000000ULL;  /* 100ms */

    pthread_mutex_init(&g_regulator->lock, NULL);

    return CMAP_OK;
}

/*
 * Destroy regulator
 */
void cmap_regulator_destroy(void)
{
    if (g_regulator) {
        pthread_mutex_destroy(&g_regulator->lock);
        free(g_regulator);
        g_regulator = NULL;
    }
}

/*
 * Request permission to migrate bytes
 *
 * Returns allowed bytes (may be less than requested if rate limited)
 */
size_t cmap_regulator_acquire(size_t bytes_requested)
{
    if (!g_regulator) {
        return bytes_requested;  /* No regulation */
    }

    pthread_mutex_lock(&g_regulator->lock);

    uint64_t now = get_time_ns();
    uint64_t elapsed = now - g_regulator->window_start_ns;

    /* Reset window if expired */
    if (elapsed >= g_regulator->window_duration_ns) {
        g_regulator->window_start_ns = now;
        g_regulator->window_bytes = 0;
    }

    /* Calculate budget for current window */
    uint64_t budget = (g_regulator->current_rate_bps *
                       g_regulator->window_duration_ns) / 1000000000ULL;

    uint64_t remaining = 0;
    if (budget > g_regulator->window_bytes) {
        remaining = budget - g_regulator->window_bytes;
    }

    size_t allowed = CMAP_MIN(bytes_requested, remaining);
    g_regulator->window_bytes += allowed;

    pthread_mutex_unlock(&g_regulator->lock);

    return allowed;
}

/*
 * Report migration outcome for benefit tracking
 */
void cmap_regulator_report(size_t bytes_migrated,
                           bool is_promotion,
                           uint32_t benefit)
{
    if (!g_regulator) return;

    pthread_mutex_lock(&g_regulator->lock);

    g_regulator->migrations_total++;
    g_regulator->benefit_score += benefit;

    if (is_promotion) {
        g_regulator->recent_promotions++;
    } else {
        g_regulator->recent_demotions++;
    }

    pthread_mutex_unlock(&g_regulator->lock);
}

/*
 * Report thrashing event (page migrated back quickly)
 */
void cmap_regulator_report_thrash(void)
{
    if (!g_regulator) return;

    pthread_mutex_lock(&g_regulator->lock);
    g_regulator->thrash_count++;

    /* Reduce rate if too much thrashing */
    if (g_regulator->thrash_count > 100) {
        g_regulator->current_rate_bps =
            CMAP_MAX(g_regulator->current_rate_bps / 2,
                     g_regulator->max_rate_bps / 10);

        CMAP_LOG_WARN("Thrashing detected, reducing migration rate to %lu MB/s",
                      g_regulator->current_rate_bps / (1024 * 1024));

        g_regulator->thrash_count = 0;
    }

    pthread_mutex_unlock(&g_regulator->lock);
}

/*
 * Adjust rate based on observed benefit
 */
void cmap_regulator_adjust(void)
{
    if (!g_regulator) return;

    pthread_mutex_lock(&g_regulator->lock);

    /* Simple adjustment: if benefit is good, increase rate */
    uint64_t avg_benefit = 0;
    if (g_regulator->migrations_total > 0) {
        avg_benefit = g_regulator->benefit_score / g_regulator->migrations_total;
    }

    if (avg_benefit > 50 && g_regulator->thrash_count < 10) {
        /* Good benefit, low thrashing - increase rate */
        g_regulator->current_rate_bps =
            CMAP_MIN(g_regulator->current_rate_bps * 11 / 10,
                     g_regulator->max_rate_bps);
    } else if (avg_benefit < 10 || g_regulator->thrash_count > 50) {
        /* Poor benefit or high thrashing - decrease rate */
        g_regulator->current_rate_bps =
            CMAP_MAX(g_regulator->current_rate_bps * 9 / 10,
                     g_regulator->max_rate_bps / 10);
    }

    /* Reset counters for next period */
    g_regulator->benefit_score = 0;
    g_regulator->migrations_total = 0;
    g_regulator->recent_promotions = 0;
    g_regulator->recent_demotions = 0;

    pthread_mutex_unlock(&g_regulator->lock);
}

/*
 * Get current regulation stats
 */
void cmap_regulator_stats(uint64_t *current_rate,
                          uint64_t *migrations,
                          uint64_t *thrash_count)
{
    if (!g_regulator) {
        if (current_rate) *current_rate = 0;
        if (migrations) *migrations = 0;
        if (thrash_count) *thrash_count = 0;
        return;
    }

    pthread_mutex_lock(&g_regulator->lock);

    if (current_rate) *current_rate = g_regulator->current_rate_bps;
    if (migrations) *migrations = g_regulator->migrations_total;
    if (thrash_count) *thrash_count = g_regulator->thrash_count;

    pthread_mutex_unlock(&g_regulator->lock);
}
