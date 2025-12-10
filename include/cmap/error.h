/*
 * CMAP - Error codes and error handling
 */

#ifndef CMAP_ERROR_H
#define CMAP_ERROR_H

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Error codes
 *
 * Negative values indicate errors.
 * Zero indicates success.
 * Positive values may indicate warnings or special conditions.
 */
typedef enum cmap_error {
    /* Success */
    CMAP_OK                     = 0,

    /* General errors (-1 to -99) */
    CMAP_ERR_UNKNOWN            = -1,
    CMAP_ERR_INVALID_ARG        = -2,
    CMAP_ERR_NULL_PTR           = -3,
    CMAP_ERR_OUT_OF_MEMORY      = -4,
    CMAP_ERR_NOT_INITIALIZED    = -5,
    CMAP_ERR_ALREADY_INIT       = -6,
    CMAP_ERR_NOT_SUPPORTED      = -7,
    CMAP_ERR_PERMISSION         = -8,
    CMAP_ERR_TIMEOUT            = -9,
    CMAP_ERR_BUSY               = -10,
    CMAP_ERR_INTERRUPTED        = -11,

    /* NUMA/Memory errors (-100 to -199) */
    CMAP_ERR_NUMA_UNAVAIL       = -100,
    CMAP_ERR_HBM_NOT_FOUND      = -101,
    CMAP_ERR_HBM_ALLOC_FAIL     = -102,
    CMAP_ERR_MBIND_FAIL         = -103,
    CMAP_ERR_HUGEPAGE_FAIL      = -104,
    CMAP_ERR_MMAP_FAIL          = -105,
    CMAP_ERR_INVALID_NODE       = -106,

    /* Column/Buffer errors (-200 to -299) */
    CMAP_ERR_COLUMN_FULL        = -200,
    CMAP_ERR_PFN_NOT_FOUND      = -201,
    CMAP_ERR_PFN_EXISTS         = -202,
    CMAP_ERR_INVALID_COLUMN     = -203,
    CMAP_ERR_BUFFER_OVERFLOW    = -204,
    CMAP_ERR_INVALID_INDEX      = -205,

    /* Scan errors (-300 to -399) */
    CMAP_ERR_SCAN_FAIL          = -300,
    CMAP_ERR_INVALID_PREDICATE  = -301,
    CMAP_ERR_BITSET_ALLOC       = -302,
    CMAP_ERR_IAA_UNAVAIL        = -303,
    CMAP_ERR_IAA_SUBMIT_FAIL    = -304,
    CMAP_ERR_IAA_TIMEOUT        = -305,

    /* Migration errors (-400 to -499) */
    CMAP_ERR_MIGRATE_FAIL       = -400,
    CMAP_ERR_MOVE_PAGES_FAIL    = -401,
    CMAP_ERR_DSA_UNAVAIL        = -402,
    CMAP_ERR_DSA_SUBMIT_FAIL    = -403,
    CMAP_ERR_DSA_TIMEOUT        = -404,
    CMAP_ERR_RATE_LIMITED       = -405,
    CMAP_ERR_PAGE_LOCKED        = -406,

    /* Ingest errors (-500 to -599) */
    CMAP_ERR_INGEST_FAIL        = -500,
    CMAP_ERR_INVALID_SOURCE     = -501,
    CMAP_ERR_RINGBUF_FAIL       = -502,
    CMAP_ERR_EBPF_LOAD_FAIL     = -503,
    CMAP_ERR_DAMON_UNAVAIL      = -504,
    CMAP_ERR_PEBS_UNAVAIL       = -505,
    CMAP_ERR_PML_UNAVAIL        = -506,

    /* Policy errors (-600 to -699) */
    CMAP_ERR_INVALID_POLICY     = -600,
    CMAP_ERR_POLICY_CONFLICT    = -601,

    /* Accelerator errors (-700 to -799) */
    CMAP_ERR_ACCEL_UNAVAIL      = -700,
    CMAP_ERR_ACCEL_INIT_FAIL    = -701,
    CMAP_ERR_ACCEL_BUSY         = -702,
    CMAP_ERR_ACCEL_ERROR        = -703,

    /* System errors (-900 to -999) */
    CMAP_ERR_SYSCALL            = -900,
    CMAP_ERR_KERNEL_VERSION     = -901,
    CMAP_ERR_CONFIG_FILE        = -902,
} cmap_error_t;

/*
 * Get human-readable error message
 */
const char *cmap_strerror(cmap_error_t err);

/*
 * Get the last error for the current thread
 */
cmap_error_t cmap_get_last_error(void);

/*
 * Set the last error for the current thread
 */
void cmap_set_last_error(cmap_error_t err);

/*
 * Clear the last error
 */
void cmap_clear_error(void);

/*
 * Check if an error code indicates success
 */
static inline bool cmap_is_ok(cmap_error_t err) {
    return err >= 0;
}

/*
 * Check if an error code indicates failure
 */
static inline bool cmap_is_error(cmap_error_t err) {
    return err < 0;
}

/*
 * Logging levels
 */
typedef enum cmap_log_level {
    CMAP_LOG_ERROR  = 0,
    CMAP_LOG_WARN   = 1,
    CMAP_LOG_INFO   = 2,
    CMAP_LOG_DEBUG  = 3,
    CMAP_LOG_TRACE  = 4,
} cmap_log_level_t;

/*
 * Set global log level
 */
void cmap_set_log_level(cmap_log_level_t level);

/*
 * Log callback type
 */
typedef void (*cmap_log_callback_t)(cmap_log_level_t level,
                                    const char *file,
                                    int line,
                                    const char *fmt,
                                    ...);

/*
 * Set custom log callback
 */
void cmap_set_log_callback(cmap_log_callback_t callback);

/*
 * Internal logging macros
 */
#ifdef CMAP_DEBUG
    #define CMAP_LOG(level, fmt, ...) \
        cmap_log_internal(level, __FILE__, __LINE__, fmt, ##__VA_ARGS__)
#else
    #define CMAP_LOG(level, fmt, ...) \
        do { if (level <= CMAP_LOG_WARN) \
            cmap_log_internal(level, __FILE__, __LINE__, fmt, ##__VA_ARGS__); \
        } while (0)
#endif

#define CMAP_LOG_ERROR(fmt, ...)  CMAP_LOG(CMAP_LOG_ERROR, fmt, ##__VA_ARGS__)
#define CMAP_LOG_WARN(fmt, ...)   CMAP_LOG(CMAP_LOG_WARN, fmt, ##__VA_ARGS__)
#define CMAP_LOG_INFO(fmt, ...)   CMAP_LOG(CMAP_LOG_INFO, fmt, ##__VA_ARGS__)
#define CMAP_LOG_DEBUG(fmt, ...)  CMAP_LOG(CMAP_LOG_DEBUG, fmt, ##__VA_ARGS__)
#define CMAP_LOG_TRACE(fmt, ...)  CMAP_LOG(CMAP_LOG_TRACE, fmt, ##__VA_ARGS__)

/* Internal log function */
void cmap_log_internal(cmap_log_level_t level,
                       const char *file,
                       int line,
                       const char *fmt,
                       ...);

#ifdef __cplusplus
}
#endif

#endif /* CMAP_ERROR_H */
