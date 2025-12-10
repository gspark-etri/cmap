/*
 * CMAP - Continuous, Compressed, Accelerator-assisted Hotness MAP
 *
 * Main public API header
 *
 * CMAP provides an efficient execution layer for tiered memory management,
 * featuring:
 * - Columnar metadata storage in HBM for cache-efficient scans
 * - IAA-accelerated scan operations
 * - DSA-accelerated page migrations
 * - Integration with existing policies (TPP, DAMON, etc.)
 */

#ifndef CMAP_H
#define CMAP_H

#include "types.h"
#include "error.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Forward declarations
 */
typedef struct cmap_ctx cmap_ctx_t;

/* ========================================================================
 * Lifecycle Management
 * ======================================================================== */

/*
 * Initialize CMAP context
 *
 * @param flags     Initialization flags (see cmap_flags_t)
 * @return          Context pointer on success, NULL on failure
 *
 * The context manages all CMAP resources including:
 * - HBM-pinned columnar metadata buffers
 * - Accelerator handles (IAA/DSA)
 * - Worker threads and synchronization
 *
 * Example:
 *   cmap_ctx_t *ctx = cmap_init(CMAP_FLAG_ACCEL_AUTO | CMAP_FLAG_HBM_PIN);
 *   if (!ctx) {
 *       fprintf(stderr, "Init failed: %s\n", cmap_strerror(cmap_get_last_error()));
 *   }
 */
cmap_ctx_t *cmap_init(uint32_t flags);

/*
 * Initialize with custom configuration
 *
 * @param flags     Initialization flags
 * @param config    Configuration structure (NULL for defaults)
 * @return          Context pointer on success, NULL on failure
 */
cmap_ctx_t *cmap_init_with_config(uint32_t flags, const cmap_policy_t *config);

/*
 * Shutdown and cleanup CMAP context
 *
 * @param ctx       Context to destroy
 *
 * This will:
 * - Stop all worker threads
 * - Flush pending operations
 * - Release HBM buffers
 * - Close accelerator handles
 */
void cmap_close(cmap_ctx_t *ctx);

/* ========================================================================
 * Data Ingestion
 * ======================================================================== */

/*
 * Ingest a single event
 *
 * @param ctx       CMAP context
 * @param src       Data source type
 * @param event     Event data
 * @return          CMAP_OK on success, error code on failure
 */
cmap_error_t cmap_ingest_event(cmap_ctx_t *ctx,
                                cmap_src_t src,
                                const cmap_event_t *event);

/*
 * Ingest a batch of events (more efficient)
 *
 * @param ctx       CMAP context
 * @param src       Data source type
 * @param events    Array of events
 * @param count     Number of events
 * @return          Number of events successfully ingested, or negative error
 */
int cmap_ingest_batch(cmap_ctx_t *ctx,
                      cmap_src_t src,
                      const cmap_event_t *events,
                      size_t count);

/*
 * Ingest raw buffer (source-specific format)
 *
 * @param ctx       CMAP context
 * @param src       Data source type
 * @param buf       Raw data buffer
 * @param len       Buffer length in bytes
 * @return          CMAP_OK on success, error code on failure
 */
cmap_error_t cmap_ingest_raw(cmap_ctx_t *ctx,
                              cmap_src_t src,
                              const void *buf,
                              size_t len);

/* ========================================================================
 * Scanning and Selection
 * ======================================================================== */

/*
 * Scan columns and find pages matching predicate
 *
 * @param ctx       CMAP context
 * @param pred      Predicate (conditions to match)
 * @param out       Output bitset (will be allocated if NULL)
 * @return          CMAP_OK on success, error code on failure
 *
 * Example - find hot pages:
 *   cmap_condition_t conds[] = {
 *       { CMAP_COL_COUNT, CMAP_OP_GE, 5 },
 *       { CMAP_COL_IDLE, CMAP_OP_LE, 2 }
 *   };
 *   cmap_predicate_t pred = { conds, 2, false };  // AND logic
 *   cmap_bitset_t result = {0};
 *   cmap_scan(ctx, &pred, &result);
 */
cmap_error_t cmap_scan(cmap_ctx_t *ctx,
                        const cmap_predicate_t *pred,
                        cmap_bitset_t *out);

/*
 * Convenience: scan for hot pages (promotion candidates)
 *
 * @param ctx       CMAP context
 * @param out       Output bitset
 * @return          CMAP_OK on success, error code on failure
 *
 * Uses policy thresholds: count >= hot_count_threshold
 */
cmap_error_t cmap_scan_hot(cmap_ctx_t *ctx, cmap_bitset_t *out);

/*
 * Convenience: scan for cold pages (demotion candidates)
 *
 * @param ctx       CMAP context
 * @param out       Output bitset
 * @return          CMAP_OK on success, error code on failure
 *
 * Uses policy thresholds: idle >= cold_idle_threshold
 */
cmap_error_t cmap_scan_cold(cmap_ctx_t *ctx, cmap_bitset_t *out);

/* ========================================================================
 * Migration
 * ======================================================================== */

/*
 * Migrate pages from one tier to another
 *
 * @param ctx       CMAP context
 * @param pages     Bitset of pages to migrate
 * @param src_tier  Source tier
 * @param dst_tier  Destination tier
 * @return          Number of pages migrated, or negative error
 *
 * This uses DSA if available, falling back to move_pages().
 * Migration is rate-limited according to policy settings.
 */
int cmap_migrate(cmap_ctx_t *ctx,
                 const cmap_bitset_t *pages,
                 cmap_tier_t src_tier,
                 cmap_tier_t dst_tier);

/*
 * Convenience: promote pages to faster tier
 *
 * @param ctx       CMAP context
 * @param pages     Bitset of pages to promote
 * @return          Number of pages promoted, or negative error
 *
 * DDR -> HBM, CXL -> DDR
 */
int cmap_promote(cmap_ctx_t *ctx, const cmap_bitset_t *pages);

/*
 * Convenience: demote pages to slower tier
 *
 * @param ctx       CMAP context
 * @param pages     Bitset of pages to demote
 * @return          Number of pages demoted, or negative error
 *
 * HBM -> DDR, DDR -> CXL
 */
int cmap_demote(cmap_ctx_t *ctx, const cmap_bitset_t *pages);

/* ========================================================================
 * Policy Configuration
 * ======================================================================== */

/*
 * Set policy parameters
 *
 * @param ctx       CMAP context
 * @param policy    New policy configuration
 * @return          CMAP_OK on success, error code on failure
 */
cmap_error_t cmap_policy_set(cmap_ctx_t *ctx, const cmap_policy_t *policy);

/*
 * Get current policy parameters
 *
 * @param ctx       CMAP context
 * @param policy    Output policy configuration
 * @return          CMAP_OK on success, error code on failure
 */
cmap_error_t cmap_policy_get(cmap_ctx_t *ctx, cmap_policy_t *policy);

/* ========================================================================
 * Statistics and Monitoring
 * ======================================================================== */

/*
 * Get current statistics
 *
 * @param ctx       CMAP context
 * @param stats     Output statistics structure
 * @return          CMAP_OK on success, error code on failure
 */
cmap_error_t cmap_stats_get(cmap_ctx_t *ctx, cmap_stats_t *stats);

/*
 * Reset statistics counters
 *
 * @param ctx       CMAP context
 * @return          CMAP_OK on success, error code on failure
 */
cmap_error_t cmap_stats_reset(cmap_ctx_t *ctx);

/* ========================================================================
 * Epoch Management
 * ======================================================================== */

/*
 * Trigger epoch processing
 *
 * @param ctx       CMAP context
 * @return          CMAP_OK on success, error code on failure
 *
 * This applies decay to counters and advances the epoch.
 * Normally called automatically by the daemon, but can be
 * triggered manually for testing.
 */
cmap_error_t cmap_epoch_tick(cmap_ctx_t *ctx);

/* ========================================================================
 * Bitset Operations
 * ======================================================================== */

/*
 * Allocate a bitset
 *
 * @param bs        Bitset structure
 * @param num_bits  Number of bits needed
 * @return          CMAP_OK on success, error code on failure
 */
cmap_error_t cmap_bitset_alloc(cmap_bitset_t *bs, size_t num_bits);

/*
 * Free a bitset
 */
void cmap_bitset_free(cmap_bitset_t *bs);

/*
 * Clear all bits
 */
void cmap_bitset_clear(cmap_bitset_t *bs);

/*
 * Set a bit
 */
void cmap_bitset_set(cmap_bitset_t *bs, size_t idx);

/*
 * Clear a bit
 */
void cmap_bitset_unset(cmap_bitset_t *bs, size_t idx);

/*
 * Test a bit
 */
bool cmap_bitset_test(const cmap_bitset_t *bs, size_t idx);

/*
 * Count set bits (popcount)
 */
size_t cmap_bitset_popcount(cmap_bitset_t *bs);

/*
 * AND two bitsets (dst &= src)
 */
void cmap_bitset_and(cmap_bitset_t *dst, const cmap_bitset_t *src);

/*
 * OR two bitsets (dst |= src)
 */
void cmap_bitset_or(cmap_bitset_t *dst, const cmap_bitset_t *src);

/*
 * Iterate over set bits
 *
 * @param bs        Bitset
 * @param pos       Current position (initialize to 0)
 * @return          Next set bit index, or -1 if none
 *
 * Example:
 *   size_t pos = 0;
 *   int idx;
 *   while ((idx = cmap_bitset_next(bs, &pos)) >= 0) {
 *       printf("Bit %d is set\n", idx);
 *   }
 */
int cmap_bitset_next(const cmap_bitset_t *bs, size_t *pos);

/* ========================================================================
 * Query Functions
 * ======================================================================== */

/*
 * Get page metadata
 *
 * @param ctx       CMAP context
 * @param pfn       Page frame number
 * @param count     Output: access count (can be NULL)
 * @param idle      Output: idle epochs (can be NULL)
 * @param tier      Output: current tier (can be NULL)
 * @return          CMAP_OK on success, CMAP_ERR_PFN_NOT_FOUND if not tracked
 */
cmap_error_t cmap_page_get(cmap_ctx_t *ctx,
                            uint64_t pfn,
                            uint32_t *count,
                            uint32_t *idle,
                            cmap_tier_t *tier);

/*
 * Check if accelerators are available
 *
 * @param ctx       CMAP context
 * @param iaa       Output: IAA available
 * @param dsa       Output: DSA available
 */
void cmap_accel_status(cmap_ctx_t *ctx, bool *iaa, bool *dsa);

/*
 * Get NUMA topology info
 *
 * @param ctx           CMAP context
 * @param hbm_node      Output: HBM NUMA node (-1 if not found)
 * @param ddr_nodes     Output: array of DDR NUMA nodes
 * @param num_ddr       Output: number of DDR nodes
 */
void cmap_numa_info(cmap_ctx_t *ctx,
                    int *hbm_node,
                    int *ddr_nodes,
                    int *num_ddr);

/* ========================================================================
 * Version Info
 * ======================================================================== */

#define CMAP_VERSION_MAJOR  0
#define CMAP_VERSION_MINOR  1
#define CMAP_VERSION_PATCH  0
#define CMAP_VERSION_STRING "0.1.0"

/*
 * Get version string
 */
const char *cmap_version(void);

#ifdef __cplusplus
}
#endif

#endif /* CMAP_H */
