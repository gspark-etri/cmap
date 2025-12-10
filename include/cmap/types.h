/*
 * CMAP - Continuous, Compressed, Accelerator-assisted Hotness MAP
 *
 * Core type definitions for tiered memory management
 */

#ifndef CMAP_TYPES_H
#define CMAP_TYPES_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Memory Tier Definitions
 */
typedef enum cmap_tier {
    CMAP_TIER_HBM       = 0,    /* High Bandwidth Memory (fastest) */
    CMAP_TIER_DDR       = 1,    /* Standard DDR memory */
    CMAP_TIER_CXL       = 2,    /* CXL-attached memory (slowest) */
    CMAP_TIER_COMPRESSED = 3,   /* Compressed tier (special) */
    CMAP_TIER_MAX       = 4
} cmap_tier_t;

/*
 * Initialization Flags
 */
typedef enum cmap_flags {
    CMAP_FLAG_NONE          = 0,
    CMAP_FLAG_ACCEL_AUTO    = (1 << 0),  /* Auto-detect accelerators (IAA/DSA) */
    CMAP_FLAG_HBM_PIN       = (1 << 1),  /* Pin metadata buffer to HBM */
    CMAP_FLAG_FALLBACK_SIMD = (1 << 2),  /* Allow SIMD fallback if no HW accel */
    CMAP_FLAG_EMULATION     = (1 << 3),  /* Force emulation mode (for testing) */
    CMAP_FLAG_VM_MODE       = (1 << 4),  /* Enable VM-specific features (PML) */
    CMAP_FLAG_VERBOSE       = (1 << 5),  /* Verbose logging */
} cmap_flags_t;

/*
 * Data Source Types (for ingest)
 */
typedef enum cmap_src {
    CMAP_SRC_NONE       = 0,
    CMAP_SRC_A_BIT      = 1,    /* Access bit scanning */
    CMAP_SRC_PAGE_FAULT = 2,    /* Page fault events (eBPF) */
    CMAP_SRC_DAMON      = 3,    /* DAMON region samples */
    CMAP_SRC_PEBS       = 4,    /* Intel PEBS LLC miss samples */
    CMAP_SRC_PML        = 5,    /* Intel PML (VM write tracking) */
    CMAP_SRC_CUSTOM     = 6,    /* User-defined source */
    CMAP_SRC_MAX
} cmap_src_t;

/*
 * Page metadata columns (SoA - Structure of Arrays)
 *
 * This columnar layout enables:
 * - Cache-efficient sequential scans
 * - SIMD/IAA vectorized operations
 * - Better memory locality in HBM
 */
typedef struct cmap_columns {
    /* Core hotness metrics */
    uint32_t *count;        /* Access count in current epoch */
    uint32_t *idle;         /* Idle time (epochs since last access) */
    uint8_t  *tier;         /* Current memory tier */

    /* Extended metrics (optional) */
    uint32_t *aol;          /* Amortized Offcore Latency (for SOAR/Alto) */
    uint8_t  *epoch_ts;     /* Last update epoch timestamp */
    uint16_t *flags;        /* Per-page flags */

    /* Index mapping: PFN -> slot index */
    uint64_t *pfn_to_idx;   /* Sparse array or hash for PFN lookup */
    uint64_t *idx_to_pfn;   /* Reverse mapping: slot -> PFN */

    /* Capacity management */
    size_t capacity;        /* Total slots allocated */
    size_t used;            /* Currently used slots */
    size_t hbm_size;        /* Size of HBM-pinned region */

    /* Memory info */
    int numa_node;          /* NUMA node where columns are allocated */
    bool is_hbm_pinned;     /* Whether pinned to HBM */
} cmap_columns_t;

/*
 * Predicate operators for scan conditions
 */
typedef enum cmap_pred_op {
    CMAP_OP_GE = 0,     /* >= */
    CMAP_OP_LE = 1,     /* <= */
    CMAP_OP_GT = 2,     /* > */
    CMAP_OP_LT = 3,     /* < */
    CMAP_OP_EQ = 4,     /* == */
    CMAP_OP_NE = 5,     /* != */
} cmap_pred_op_t;

/*
 * Column identifiers for predicates
 */
typedef enum cmap_column_id {
    CMAP_COL_COUNT  = 0,
    CMAP_COL_IDLE   = 1,
    CMAP_COL_TIER   = 2,
    CMAP_COL_AOL    = 3,
    CMAP_COL_FLAGS  = 4,
} cmap_column_id_t;

/*
 * Single condition in a predicate
 */
typedef struct cmap_condition {
    cmap_column_id_t column;    /* Which column to check */
    cmap_pred_op_t op;          /* Comparison operator */
    uint32_t value;             /* Value to compare against */
} cmap_condition_t;

/*
 * Predicate: a set of conditions combined with AND/OR
 *
 * Example predicates:
 * - Promotion: count >= 5 AND idle <= 2
 * - Demotion:  idle >= 10 OR tier == HBM
 */
typedef struct cmap_predicate {
    cmap_condition_t *conditions;   /* Array of conditions */
    size_t num_conditions;          /* Number of conditions */
    bool is_or;                     /* true: OR logic, false: AND logic */
} cmap_predicate_t;

/*
 * Bitset for scan results
 *
 * Represents which pages matched the predicate.
 * Optimized for SIMD operations (64-bit aligned).
 */
typedef struct cmap_bitset {
    uint64_t *bits;         /* Bit array (1 = matched) */
    size_t num_bits;        /* Total number of bits */
    size_t num_words;       /* Number of 64-bit words */
    size_t num_set;         /* Count of set bits (cached) */
    bool count_valid;       /* Whether num_set is up-to-date */
} cmap_bitset_t;

/*
 * Policy configuration
 */
typedef struct cmap_policy {
    /* Thresholds */
    uint32_t hot_count_threshold;   /* count >= this -> hot candidate */
    uint32_t cold_idle_threshold;   /* idle >= this -> cold candidate */
    uint32_t aol_threshold;         /* AOL threshold for promotion */

    /* Timing */
    uint32_t epoch_ms;              /* Epoch duration in milliseconds */
    uint32_t scan_interval_ms;      /* How often to scan for candidates */

    /* Rate limiting (Alto-style) */
    uint64_t rate_limit_bytes_per_sec;  /* Max migration bandwidth */
    uint32_t batch_size;                /* Pages per migration batch */

    /* Decay */
    float count_decay_factor;       /* Multiplicative decay per epoch */
    bool enable_decay;              /* Whether to apply decay */
} cmap_policy_t;

/*
 * Runtime statistics
 */
typedef struct cmap_stats {
    /* Page tracking */
    uint64_t pages_tracked;         /* Total pages in CMAP */
    uint64_t pages_hbm;             /* Pages in HBM tier */
    uint64_t pages_ddr;             /* Pages in DDR tier */
    uint64_t pages_cxl;             /* Pages in CXL tier */

    /* Migration counters */
    uint64_t promotions_total;      /* Total pages promoted */
    uint64_t demotions_total;       /* Total pages demoted */
    uint64_t migrations_bytes;      /* Total bytes migrated */

    /* Scan performance */
    uint64_t scans_total;           /* Total scan operations */
    uint64_t scan_time_us;          /* Cumulative scan time */
    uint64_t scan_pages_total;      /* Total pages scanned */

    /* Migration performance */
    uint64_t migrate_time_us;       /* Cumulative migration time */
    uint64_t migrate_batches;       /* Number of migration batches */

    /* Ingest stats */
    uint64_t ingest_events;         /* Total events ingested */
    uint64_t ingest_bytes;          /* Total bytes ingested */

    /* Accelerator usage */
    uint64_t iaa_ops;               /* IAA operations performed */
    uint64_t dsa_ops;               /* DSA operations performed */
    uint64_t simd_ops;              /* SIMD fallback operations */
    uint64_t scalar_ops;            /* Scalar fallback operations */

    /* Errors */
    uint64_t errors_total;          /* Total error count */
    uint64_t migration_failures;    /* Failed migrations */
} cmap_stats_t;

/*
 * Event structure for ingest (from eBPF/DAMON/PEBS)
 */
typedef struct cmap_event {
    uint64_t timestamp_ns;      /* Event timestamp */
    uint64_t pfn;               /* Page Frame Number */
    uint32_t pid;               /* Process ID (optional) */
    uint16_t count;             /* Access count (for batched events) */
    uint8_t  event_type;        /* cmap_src_t */
    uint8_t  flags;             /* Event-specific flags */
} __attribute__((packed)) cmap_event_t;

/*
 * Page flags
 */
#define CMAP_PAGE_FLAG_NONE         0x00
#define CMAP_PAGE_FLAG_LOCKED       0x01    /* Page is locked (no migration) */
#define CMAP_PAGE_FLAG_DIRTY        0x02    /* Page was recently written */
#define CMAP_PAGE_FLAG_PROMOTING    0x04    /* Migration in progress (up) */
#define CMAP_PAGE_FLAG_DEMOTING     0x08    /* Migration in progress (down) */
#define CMAP_PAGE_FLAG_HUGE         0x10    /* Part of huge page */
#define CMAP_PAGE_FLAG_PINNED       0x20    /* Pinned, don't migrate */

/*
 * Constants
 */
#define CMAP_PAGE_SIZE          4096
#define CMAP_PAGE_SHIFT         12
#define CMAP_HUGE_PAGE_SIZE     (2 * 1024 * 1024)
#define CMAP_HUGE_PAGE_SHIFT    21

#define CMAP_MAX_NUMA_NODES     16
#define CMAP_MAX_CONDITIONS     8
#define CMAP_DEFAULT_EPOCH_MS   50
#define CMAP_DEFAULT_BATCH_SIZE 256

/*
 * Utility macros
 */
#define CMAP_PFN_TO_ADDR(pfn)   ((void *)((uint64_t)(pfn) << CMAP_PAGE_SHIFT))
#define CMAP_ADDR_TO_PFN(addr)  ((uint64_t)(addr) >> CMAP_PAGE_SHIFT)

#define CMAP_ALIGN_UP(x, align)     (((x) + (align) - 1) & ~((align) - 1))
#define CMAP_ALIGN_DOWN(x, align)   ((x) & ~((align) - 1))

#define CMAP_MIN(a, b)  ((a) < (b) ? (a) : (b))
#define CMAP_MAX(a, b)  ((a) > (b) ? (a) : (b))

#ifdef __cplusplus
}
#endif

#endif /* CMAP_TYPES_H */
