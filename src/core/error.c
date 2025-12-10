/*
 * CMAP - Error handling and logging
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <time.h>
#include <pthread.h>

#include "cmap/cmap.h"

/* Thread-local last error */
static __thread cmap_error_t tls_last_error = CMAP_OK;

/* Global log level */
static cmap_log_level_t g_log_level = CMAP_LOG_INFO;

/* Custom log callback */
static cmap_log_callback_t g_log_callback = NULL;

/* Log level names */
static const char *log_level_names[] = {
    "ERROR",
    "WARN",
    "INFO",
    "DEBUG",
    "TRACE"
};

/*
 * Error code to string mapping
 */
const char *cmap_strerror(cmap_error_t err)
{
    switch (err) {
        case CMAP_OK:                   return "Success";
        case CMAP_ERR_UNKNOWN:          return "Unknown error";
        case CMAP_ERR_INVALID_ARG:      return "Invalid argument";
        case CMAP_ERR_NULL_PTR:         return "Null pointer";
        case CMAP_ERR_OUT_OF_MEMORY:    return "Out of memory";
        case CMAP_ERR_NOT_INITIALIZED:  return "Not initialized";
        case CMAP_ERR_ALREADY_INIT:     return "Already initialized";
        case CMAP_ERR_NOT_SUPPORTED:    return "Not supported";
        case CMAP_ERR_PERMISSION:       return "Permission denied";
        case CMAP_ERR_TIMEOUT:          return "Timeout";
        case CMAP_ERR_BUSY:             return "Resource busy";
        case CMAP_ERR_INTERRUPTED:      return "Interrupted";

        case CMAP_ERR_NUMA_UNAVAIL:     return "NUMA not available";
        case CMAP_ERR_HBM_NOT_FOUND:    return "HBM not found";
        case CMAP_ERR_HBM_ALLOC_FAIL:   return "HBM allocation failed";
        case CMAP_ERR_MBIND_FAIL:       return "mbind failed";
        case CMAP_ERR_HUGEPAGE_FAIL:    return "Hugepage allocation failed";
        case CMAP_ERR_MMAP_FAIL:        return "mmap failed";
        case CMAP_ERR_INVALID_NODE:     return "Invalid NUMA node";

        case CMAP_ERR_COLUMN_FULL:      return "Column buffer full";
        case CMAP_ERR_PFN_NOT_FOUND:    return "PFN not found";
        case CMAP_ERR_PFN_EXISTS:       return "PFN already exists";
        case CMAP_ERR_INVALID_COLUMN:   return "Invalid column";
        case CMAP_ERR_BUFFER_OVERFLOW:  return "Buffer overflow";
        case CMAP_ERR_INVALID_INDEX:    return "Invalid index";

        case CMAP_ERR_SCAN_FAIL:        return "Scan failed";
        case CMAP_ERR_INVALID_PREDICATE: return "Invalid predicate";
        case CMAP_ERR_BITSET_ALLOC:     return "Bitset allocation failed";
        case CMAP_ERR_IAA_UNAVAIL:      return "IAA not available";
        case CMAP_ERR_IAA_SUBMIT_FAIL:  return "IAA submit failed";
        case CMAP_ERR_IAA_TIMEOUT:      return "IAA timeout";

        case CMAP_ERR_MIGRATE_FAIL:     return "Migration failed";
        case CMAP_ERR_MOVE_PAGES_FAIL:  return "move_pages failed";
        case CMAP_ERR_DSA_UNAVAIL:      return "DSA not available";
        case CMAP_ERR_DSA_SUBMIT_FAIL:  return "DSA submit failed";
        case CMAP_ERR_DSA_TIMEOUT:      return "DSA timeout";
        case CMAP_ERR_RATE_LIMITED:     return "Rate limited";
        case CMAP_ERR_PAGE_LOCKED:      return "Page locked";

        case CMAP_ERR_INGEST_FAIL:      return "Ingest failed";
        case CMAP_ERR_INVALID_SOURCE:   return "Invalid data source";
        case CMAP_ERR_RINGBUF_FAIL:     return "Ring buffer failed";
        case CMAP_ERR_EBPF_LOAD_FAIL:   return "eBPF load failed";
        case CMAP_ERR_DAMON_UNAVAIL:    return "DAMON not available";
        case CMAP_ERR_PEBS_UNAVAIL:     return "PEBS not available";
        case CMAP_ERR_PML_UNAVAIL:      return "PML not available";

        case CMAP_ERR_INVALID_POLICY:   return "Invalid policy";
        case CMAP_ERR_POLICY_CONFLICT:  return "Policy conflict";

        case CMAP_ERR_ACCEL_UNAVAIL:    return "Accelerator not available";
        case CMAP_ERR_ACCEL_INIT_FAIL:  return "Accelerator init failed";
        case CMAP_ERR_ACCEL_BUSY:       return "Accelerator busy";
        case CMAP_ERR_ACCEL_ERROR:      return "Accelerator error";

        case CMAP_ERR_SYSCALL:          return "System call failed";
        case CMAP_ERR_KERNEL_VERSION:   return "Unsupported kernel version";
        case CMAP_ERR_CONFIG_FILE:      return "Configuration file error";

        default:                        return "Unknown error code";
    }
}

/*
 * Get/set thread-local last error
 */
cmap_error_t cmap_get_last_error(void)
{
    return tls_last_error;
}

void cmap_set_last_error(cmap_error_t err)
{
    tls_last_error = err;
}

void cmap_clear_error(void)
{
    tls_last_error = CMAP_OK;
}

/*
 * Set global log level
 */
void cmap_set_log_level(cmap_log_level_t level)
{
    g_log_level = level;
}

/*
 * Set custom log callback
 */
void cmap_set_log_callback(cmap_log_callback_t callback)
{
    g_log_callback = callback;
}

/*
 * Internal logging function
 */
void cmap_log_internal(cmap_log_level_t level,
                       const char *file,
                       int line,
                       const char *fmt,
                       ...)
{
    va_list args;
    char timestamp[32];
    char message[1024];
    struct timespec ts;
    struct tm tm;

    /* Check log level */
    if (level > g_log_level) {
        return;
    }

    /* Format message */
    va_start(args, fmt);
    vsnprintf(message, sizeof(message), fmt, args);
    va_end(args);

    /* Custom callback */
    if (g_log_callback) {
        va_start(args, fmt);
        g_log_callback(level, file, line, fmt, args);
        va_end(args);
        return;
    }

    /* Default logging to stderr */
    clock_gettime(CLOCK_REALTIME, &ts);
    localtime_r(&ts.tv_sec, &tm);
    snprintf(timestamp, sizeof(timestamp),
             "%02d:%02d:%02d.%03ld",
             tm.tm_hour, tm.tm_min, tm.tm_sec,
             ts.tv_nsec / 1000000);

    /* Extract filename from path */
    const char *filename = file;
    const char *slash = strrchr(file, '/');
    if (slash) {
        filename = slash + 1;
    }

    fprintf(stderr, "[%s] [%s] %s:%d: %s\n",
            timestamp,
            log_level_names[level],
            filename,
            line,
            message);

    /* Flush for errors */
    if (level <= CMAP_LOG_ERROR) {
        fflush(stderr);
    }
}

/*
 * Version string
 */
const char *cmap_version(void)
{
    return CMAP_VERSION_STRING;
}
