/*
 * CMAP - Context management
 *
 * Main context structure managing all CMAP resources.
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>

#include "cmap/cmap.h"

/* Forward declarations */
extern int cmap_numa_detect_hbm(int *hbm_nodes, int max_nodes);
extern int cmap_numa_detect_ddr(int *ddr_nodes, int max_nodes);
extern bool cmap_numa_available(void);
extern cmap_error_t cmap_columns_init(cmap_columns_t *cols, size_t capacity, int numa_node);
extern void cmap_columns_destroy(cmap_columns_t *cols);
extern bool cmap_simd_available(void);

/*
 * Internal context structure
 */
struct cmap_ctx {
    /* Initialization state */
    bool initialized;
    uint32_t flags;

    /* Columnar metadata */
    cmap_columns_t columns;

    /* Policy configuration */
    cmap_policy_t policy;

    /* Statistics */
    cmap_stats_t stats;
    pthread_mutex_t stats_lock;

    /* NUMA topology */
    int hbm_node;
    int ddr_nodes[CMAP_MAX_NUMA_NODES];
    int num_ddr_nodes;
    int cxl_nodes[CMAP_MAX_NUMA_NODES];
    int num_cxl_nodes;

    /* Accelerator state */
    bool iaa_available;
    bool dsa_available;
    bool simd_available;
    bool emulation_mode;

    /* Synchronization */
    pthread_rwlock_t columns_lock;

    /* Epoch tracking */
    uint64_t current_epoch;
    pthread_mutex_t epoch_lock;
};

/*
 * Default policy values
 */
static const cmap_policy_t default_policy = {
    .hot_count_threshold = 5,
    .cold_idle_threshold = 10,
    .aol_threshold = 0,
    .epoch_ms = CMAP_DEFAULT_EPOCH_MS,
    .scan_interval_ms = 100,
    .rate_limit_bytes_per_sec = 40ULL * 1024 * 1024 * 1024,  /* 40 GB/s */
    .batch_size = CMAP_DEFAULT_BATCH_SIZE,
    .count_decay_factor = 0.9f,
    .enable_decay = true,
};

/*
 * Detect and initialize accelerators
 */
static void detect_accelerators(cmap_ctx_t *ctx)
{
    /* Check SIMD support */
    ctx->simd_available = cmap_simd_available();
    CMAP_LOG_INFO("SIMD (AVX-512): %s",
                  ctx->simd_available ? "available" : "not available");

#ifdef CMAP_HAVE_IAA
    /* TODO: Actual IAA detection via accel-config */
    ctx->iaa_available = false;
    CMAP_LOG_INFO("IAA: not implemented yet");
#else
    ctx->iaa_available = false;
#endif

#ifdef CMAP_HAVE_DSA
    /* TODO: Actual DSA detection via accel-config */
    ctx->dsa_available = false;
    CMAP_LOG_INFO("DSA: not implemented yet");
#else
    ctx->dsa_available = false;
#endif

    /* Emulation mode */
    ctx->emulation_mode = (ctx->flags & CMAP_FLAG_EMULATION) ||
                          (!ctx->iaa_available && !ctx->dsa_available);

    if (ctx->emulation_mode) {
        CMAP_LOG_INFO("Running in emulation mode (SIMD fallback)");
    }
}

/*
 * Detect NUMA topology
 */
static void detect_numa_topology(cmap_ctx_t *ctx)
{
    int hbm_nodes[CMAP_MAX_NUMA_NODES];
    int hbm_count;

    if (!cmap_numa_available()) {
        CMAP_LOG_WARN("NUMA not available, using node 0");
        ctx->hbm_node = -1;
        ctx->ddr_nodes[0] = 0;
        ctx->num_ddr_nodes = 1;
        ctx->num_cxl_nodes = 0;
        return;
    }

    /* Detect HBM nodes */
    hbm_count = cmap_numa_detect_hbm(hbm_nodes, CMAP_MAX_NUMA_NODES);
    if (hbm_count > 0) {
        ctx->hbm_node = hbm_nodes[0];  /* Use first HBM node */
        CMAP_LOG_INFO("HBM detected on NUMA node %d", ctx->hbm_node);
    } else {
        ctx->hbm_node = -1;
        CMAP_LOG_INFO("No HBM detected");
    }

    /* Detect DDR nodes */
    ctx->num_ddr_nodes = cmap_numa_detect_ddr(ctx->ddr_nodes, CMAP_MAX_NUMA_NODES);
    CMAP_LOG_INFO("DDR nodes: %d", ctx->num_ddr_nodes);

    /* CXL detection - TODO: implement proper CXL detection */
    ctx->num_cxl_nodes = 0;
}

/*
 * Initialize CMAP context
 */
cmap_ctx_t *cmap_init(uint32_t flags)
{
    return cmap_init_with_config(flags, NULL);
}

/*
 * Initialize with custom configuration
 */
cmap_ctx_t *cmap_init_with_config(uint32_t flags, const cmap_policy_t *config)
{
    cmap_ctx_t *ctx;
    cmap_error_t err;
    int alloc_node;
    size_t initial_capacity;

    ctx = calloc(1, sizeof(cmap_ctx_t));
    if (!ctx) {
        cmap_set_last_error(CMAP_ERR_OUT_OF_MEMORY);
        return NULL;
    }

    ctx->flags = flags;

    /* Initialize locks */
    if (pthread_rwlock_init(&ctx->columns_lock, NULL) != 0) {
        free(ctx);
        cmap_set_last_error(CMAP_ERR_SYSCALL);
        return NULL;
    }

    if (pthread_mutex_init(&ctx->stats_lock, NULL) != 0) {
        pthread_rwlock_destroy(&ctx->columns_lock);
        free(ctx);
        cmap_set_last_error(CMAP_ERR_SYSCALL);
        return NULL;
    }

    if (pthread_mutex_init(&ctx->epoch_lock, NULL) != 0) {
        pthread_mutex_destroy(&ctx->stats_lock);
        pthread_rwlock_destroy(&ctx->columns_lock);
        free(ctx);
        cmap_set_last_error(CMAP_ERR_SYSCALL);
        return NULL;
    }

    /* Set policy */
    if (config) {
        ctx->policy = *config;
    } else {
        ctx->policy = default_policy;
    }

    /* Detect NUMA topology */
    detect_numa_topology(ctx);

    /* Detect accelerators */
    if (flags & CMAP_FLAG_ACCEL_AUTO) {
        detect_accelerators(ctx);
    } else {
        ctx->simd_available = cmap_simd_available();
        ctx->iaa_available = false;
        ctx->dsa_available = false;
        ctx->emulation_mode = true;
    }

    /* Determine allocation node for columns */
    if ((flags & CMAP_FLAG_HBM_PIN) && ctx->hbm_node >= 0) {
        alloc_node = ctx->hbm_node;
        CMAP_LOG_INFO("Allocating columns on HBM node %d", alloc_node);
    } else if (ctx->num_ddr_nodes > 0) {
        alloc_node = ctx->ddr_nodes[0];
        CMAP_LOG_INFO("Allocating columns on DDR node %d", alloc_node);
    } else {
        alloc_node = -1;
        CMAP_LOG_INFO("Allocating columns on local node");
    }

    /* Initialize columns */
    initial_capacity = 1024 * 1024;  /* 1M pages = 4GB memory tracking */
    err = cmap_columns_init(&ctx->columns, initial_capacity, alloc_node);
    if (err != CMAP_OK) {
        CMAP_LOG_ERROR("Failed to initialize columns: %s", cmap_strerror(err));
        pthread_mutex_destroy(&ctx->epoch_lock);
        pthread_mutex_destroy(&ctx->stats_lock);
        pthread_rwlock_destroy(&ctx->columns_lock);
        free(ctx);
        cmap_set_last_error(err);
        return NULL;
    }

    ctx->current_epoch = 0;
    ctx->initialized = true;

    CMAP_LOG_INFO("CMAP initialized: version=%s, capacity=%zu pages",
                  cmap_version(), initial_capacity);

    return ctx;
}

/*
 * Shutdown and cleanup
 */
void cmap_close(cmap_ctx_t *ctx)
{
    if (!ctx) return;

    CMAP_LOG_INFO("Shutting down CMAP...");

    ctx->initialized = false;

    /* Destroy columns */
    pthread_rwlock_wrlock(&ctx->columns_lock);
    cmap_columns_destroy(&ctx->columns);
    pthread_rwlock_unlock(&ctx->columns_lock);

    /* Destroy locks */
    pthread_mutex_destroy(&ctx->epoch_lock);
    pthread_mutex_destroy(&ctx->stats_lock);
    pthread_rwlock_destroy(&ctx->columns_lock);

    free(ctx);

    CMAP_LOG_INFO("CMAP shutdown complete");
}

/*
 * Get policy
 */
cmap_error_t cmap_policy_get(cmap_ctx_t *ctx, cmap_policy_t *policy)
{
    if (!ctx || !policy) {
        return CMAP_ERR_NULL_PTR;
    }

    *policy = ctx->policy;
    return CMAP_OK;
}

/*
 * Set policy
 */
cmap_error_t cmap_policy_set(cmap_ctx_t *ctx, const cmap_policy_t *policy)
{
    if (!ctx || !policy) {
        return CMAP_ERR_NULL_PTR;
    }

    /* Validate */
    if (policy->epoch_ms == 0 || policy->batch_size == 0) {
        return CMAP_ERR_INVALID_POLICY;
    }

    ctx->policy = *policy;
    CMAP_LOG_INFO("Policy updated: hot_threshold=%u, cold_idle=%u, epoch=%ums",
                  policy->hot_count_threshold,
                  policy->cold_idle_threshold,
                  policy->epoch_ms);

    return CMAP_OK;
}

/*
 * Get statistics
 */
cmap_error_t cmap_stats_get(cmap_ctx_t *ctx, cmap_stats_t *stats)
{
    if (!ctx || !stats) {
        return CMAP_ERR_NULL_PTR;
    }

    pthread_mutex_lock(&ctx->stats_lock);
    *stats = ctx->stats;

    /* Add live column stats */
    pthread_rwlock_rdlock(&ctx->columns_lock);
    stats->pages_tracked = ctx->columns.used;
    pthread_rwlock_unlock(&ctx->columns_lock);

    pthread_mutex_unlock(&ctx->stats_lock);

    return CMAP_OK;
}

/*
 * Reset statistics
 */
cmap_error_t cmap_stats_reset(cmap_ctx_t *ctx)
{
    if (!ctx) {
        return CMAP_ERR_NULL_PTR;
    }

    pthread_mutex_lock(&ctx->stats_lock);
    memset(&ctx->stats, 0, sizeof(ctx->stats));
    pthread_mutex_unlock(&ctx->stats_lock);

    return CMAP_OK;
}

/*
 * Get accelerator status
 */
void cmap_accel_status(cmap_ctx_t *ctx, bool *iaa, bool *dsa)
{
    if (!ctx) {
        if (iaa) *iaa = false;
        if (dsa) *dsa = false;
        return;
    }

    if (iaa) *iaa = ctx->iaa_available;
    if (dsa) *dsa = ctx->dsa_available;
}

/*
 * Get NUMA info
 */
void cmap_numa_info(cmap_ctx_t *ctx, int *hbm_node, int *ddr_nodes, int *num_ddr)
{
    if (!ctx) {
        if (hbm_node) *hbm_node = -1;
        if (num_ddr) *num_ddr = 0;
        return;
    }

    if (hbm_node) *hbm_node = ctx->hbm_node;
    if (ddr_nodes && num_ddr) {
        int n = CMAP_MIN(ctx->num_ddr_nodes, CMAP_MAX_NUMA_NODES);
        memcpy(ddr_nodes, ctx->ddr_nodes, n * sizeof(int));
        *num_ddr = n;
    } else if (num_ddr) {
        *num_ddr = ctx->num_ddr_nodes;
    }
}

/*
 * Epoch tick - advance epoch and apply decay
 */
cmap_error_t cmap_epoch_tick(cmap_ctx_t *ctx)
{
    if (!ctx) {
        return CMAP_ERR_NULL_PTR;
    }

    pthread_mutex_lock(&ctx->epoch_lock);
    ctx->current_epoch++;
    pthread_mutex_unlock(&ctx->epoch_lock);

    pthread_rwlock_wrlock(&ctx->columns_lock);

    /* Increment idle counters */
    extern void cmap_columns_increment_idle(cmap_columns_t *cols);
    cmap_columns_increment_idle(&ctx->columns);

    /* Apply decay if enabled */
    if (ctx->policy.enable_decay) {
        extern void cmap_columns_apply_decay(cmap_columns_t *cols, float decay_factor);
        cmap_columns_apply_decay(&ctx->columns, ctx->policy.count_decay_factor);
    }

    pthread_rwlock_unlock(&ctx->columns_lock);

    return CMAP_OK;
}

/*
 * Get internal columns (for scan/migrate modules)
 */
cmap_columns_t *cmap_ctx_get_columns(cmap_ctx_t *ctx)
{
    return ctx ? &ctx->columns : NULL;
}

/*
 * Get internal stats (for updating)
 */
cmap_stats_t *cmap_ctx_get_stats(cmap_ctx_t *ctx)
{
    return ctx ? &ctx->stats : NULL;
}

/*
 * Lock columns for reading
 */
void cmap_ctx_rdlock_columns(cmap_ctx_t *ctx)
{
    if (ctx) pthread_rwlock_rdlock(&ctx->columns_lock);
}

/*
 * Lock columns for writing
 */
void cmap_ctx_wrlock_columns(cmap_ctx_t *ctx)
{
    if (ctx) pthread_rwlock_wrlock(&ctx->columns_lock);
}

/*
 * Unlock columns
 */
void cmap_ctx_unlock_columns(cmap_ctx_t *ctx)
{
    if (ctx) pthread_rwlock_unlock(&ctx->columns_lock);
}

/*
 * Lock stats
 */
void cmap_ctx_lock_stats(cmap_ctx_t *ctx)
{
    if (ctx) pthread_mutex_lock(&ctx->stats_lock);
}

/*
 * Unlock stats
 */
void cmap_ctx_unlock_stats(cmap_ctx_t *ctx)
{
    if (ctx) pthread_mutex_unlock(&ctx->stats_lock);
}
