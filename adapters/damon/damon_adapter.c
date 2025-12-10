/*
 * CMAP - DAMON (Data Access MONitor) Adapter
 *
 * Integrates with Linux DAMON subsystem to receive access monitoring data.
 * DAMON provides region-based access patterns with configurable granularity.
 *
 * DAMON sysfs interface: /sys/kernel/mm/damon/admin/
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <dirent.h>
#include <sys/stat.h>
#include <pthread.h>

#include "cmap/cmap.h"

/* DAMON sysfs paths */
#define DAMON_SYSFS_BASE        "/sys/kernel/mm/damon/admin"
#define DAMON_KDAMONDS          DAMON_SYSFS_BASE "/kdamonds"
#define DAMON_NR_KDAMONDS       DAMON_KDAMONDS "/nr_kdamonds"

/* DAMON debugfs path (legacy) */
#define DAMON_DEBUGFS_BASE      "/sys/kernel/debug/damon"

/* DAMON default parameters */
#define DAMON_DEFAULT_SAMPLE_US     5000    /* 5ms */
#define DAMON_DEFAULT_AGGR_US       100000  /* 100ms */
#define DAMON_DEFAULT_UPDATE_US     1000000 /* 1s */
#define DAMON_DEFAULT_MIN_REGION    4096    /* 4KB (1 page) */
#define DAMON_DEFAULT_MAX_REGION    (512 * 1024 * 1024)  /* 512MB */

/*
 * DAMON region data
 */
typedef struct damon_region {
    uint64_t start;             /* Region start address */
    uint64_t end;               /* Region end address */
    uint32_t nr_accesses;       /* Access count in aggregation interval */
    uint32_t age;               /* Region age */
} damon_region_t;

/*
 * DAMON target process
 */
typedef struct damon_target {
    pid_t pid;
    damon_region_t *regions;
    size_t num_regions;
    size_t capacity;
} damon_target_t;

/*
 * DAMON adapter state
 */
typedef struct damon_adapter {
    /* DAMON configuration */
    uint64_t sample_us;
    uint64_t aggr_us;
    uint64_t update_us;
    uint64_t min_region;
    uint64_t max_region;

    /* Targets */
    damon_target_t *targets;
    size_t num_targets;

    /* CMAP connection */
    cmap_columns_t *columns;
    cmap_stats_t *stats;

    /* Reader thread */
    pthread_t reader_thread;
    bool running;
    bool use_sysfs;             /* true: sysfs, false: debugfs */

    /* File handles */
    int kdamond_fd;
    char kdamond_path[256];

    pthread_mutex_t lock;
} damon_adapter_t;

/* Global adapter instance */
static damon_adapter_t *g_adapter = NULL;

/*
 * Write to sysfs file
 */
static int sysfs_write(const char *path, const char *value)
{
    int fd = open(path, O_WRONLY);
    if (fd < 0) {
        CMAP_LOG_ERROR("Failed to open %s: %s", path, strerror(errno));
        return -1;
    }

    ssize_t written = write(fd, value, strlen(value));
    close(fd);

    if (written < 0) {
        CMAP_LOG_ERROR("Failed to write to %s: %s", path, strerror(errno));
        return -1;
    }

    return 0;
}

/*
 * Read from sysfs file
 */
static int sysfs_read(const char *path, char *buf, size_t len)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return -1;
    }

    ssize_t bytes = read(fd, buf, len - 1);
    close(fd);

    if (bytes < 0) {
        return -1;
    }

    buf[bytes] = '\0';
    return (int)bytes;
}

/*
 * Check if DAMON is available
 */
bool cmap_damon_available(void)
{
    struct stat st;

    /* Check sysfs interface (kernel 5.15+) */
    if (stat(DAMON_SYSFS_BASE, &st) == 0) {
        return true;
    }

    /* Check debugfs interface (older kernels) */
    if (stat(DAMON_DEBUGFS_BASE, &st) == 0) {
        return true;
    }

    return false;
}

/*
 * Initialize kdamond via sysfs
 */
static cmap_error_t setup_kdamond_sysfs(damon_adapter_t *adapter)
{
    char path[512];
    char value[64];

    /* Create kdamond */
    if (sysfs_write(DAMON_NR_KDAMONDS, "1") < 0) {
        return CMAP_ERR_DAMON_UNAVAIL;
    }

    snprintf(adapter->kdamond_path, sizeof(adapter->kdamond_path),
             "%s/0", DAMON_KDAMONDS);

    /* Set state to off initially */
    snprintf(path, sizeof(path), "%s/state", adapter->kdamond_path);
    sysfs_write(path, "off");

    /* Configure contexts */
    snprintf(path, sizeof(path), "%s/contexts/nr_contexts", adapter->kdamond_path);
    sysfs_write(path, "1");

    /* Set operations scheme (vaddr for user space) */
    snprintf(path, sizeof(path), "%s/contexts/0/operations", adapter->kdamond_path);
    sysfs_write(path, "vaddr");

    /* Configure monitoring attributes */
    snprintf(path, sizeof(path), "%s/contexts/0/monitoring_attrs/intervals/sample_us",
             adapter->kdamond_path);
    snprintf(value, sizeof(value), "%lu", adapter->sample_us);
    sysfs_write(path, value);

    snprintf(path, sizeof(path), "%s/contexts/0/monitoring_attrs/intervals/aggr_us",
             adapter->kdamond_path);
    snprintf(value, sizeof(value), "%lu", adapter->aggr_us);
    sysfs_write(path, value);

    snprintf(path, sizeof(path), "%s/contexts/0/monitoring_attrs/intervals/update_us",
             adapter->kdamond_path);
    snprintf(value, sizeof(value), "%lu", adapter->update_us);
    sysfs_write(path, value);

    snprintf(path, sizeof(path), "%s/contexts/0/monitoring_attrs/nr_regions/min",
             adapter->kdamond_path);
    snprintf(value, sizeof(value), "%lu", adapter->min_region);
    sysfs_write(path, value);

    snprintf(path, sizeof(path), "%s/contexts/0/monitoring_attrs/nr_regions/max",
             adapter->kdamond_path);
    snprintf(value, sizeof(value), "%lu", adapter->max_region);
    sysfs_write(path, value);

    return CMAP_OK;
}

/*
 * Add target PID for monitoring
 */
cmap_error_t cmap_damon_add_target(pid_t pid)
{
    if (!g_adapter) {
        return CMAP_ERR_NOT_INITIALIZED;
    }

    pthread_mutex_lock(&g_adapter->lock);

    /* Expand targets array if needed */
    if (g_adapter->num_targets >= 16) {
        pthread_mutex_unlock(&g_adapter->lock);
        return CMAP_ERR_COLUMN_FULL;
    }

    size_t idx = g_adapter->num_targets++;
    g_adapter->targets[idx].pid = pid;
    g_adapter->targets[idx].regions = NULL;
    g_adapter->targets[idx].num_regions = 0;
    g_adapter->targets[idx].capacity = 0;

    /* Add to DAMON via sysfs */
    if (g_adapter->use_sysfs) {
        char path[512];
        char value[32];

        snprintf(path, sizeof(path), "%s/contexts/0/targets/nr_targets",
                 g_adapter->kdamond_path);
        snprintf(value, sizeof(value), "%zu", g_adapter->num_targets);
        sysfs_write(path, value);

        snprintf(path, sizeof(path), "%s/contexts/0/targets/%zu/pid_target",
                 g_adapter->kdamond_path, idx);
        snprintf(value, sizeof(value), "%d", pid);
        sysfs_write(path, value);
    }

    pthread_mutex_unlock(&g_adapter->lock);

    CMAP_LOG_INFO("Added DAMON target: PID %d", pid);
    return CMAP_OK;
}

/*
 * Parse region data from sysfs
 */
static cmap_error_t read_regions_sysfs(damon_adapter_t *adapter)
{
    char path[512];
    char buf[64];

    for (size_t t = 0; t < adapter->num_targets; t++) {
        damon_target_t *target = &adapter->targets[t];

        /* Get number of regions */
        snprintf(path, sizeof(path), "%s/contexts/0/targets/%zu/regions/nr_regions",
                 adapter->kdamond_path, t);

        if (sysfs_read(path, buf, sizeof(buf)) < 0) {
            continue;
        }

        size_t nr_regions = strtoul(buf, NULL, 10);
        if (nr_regions == 0) continue;

        /* Allocate/resize regions array */
        if (nr_regions > target->capacity) {
            target->regions = realloc(target->regions,
                                       nr_regions * sizeof(damon_region_t));
            if (!target->regions) {
                return CMAP_ERR_OUT_OF_MEMORY;
            }
            target->capacity = nr_regions;
        }

        target->num_regions = nr_regions;

        /* Read each region */
        for (size_t r = 0; r < nr_regions; r++) {
            damon_region_t *region = &target->regions[r];

            snprintf(path, sizeof(path),
                     "%s/contexts/0/targets/%zu/regions/%zu/start",
                     adapter->kdamond_path, t, r);
            if (sysfs_read(path, buf, sizeof(buf)) >= 0) {
                region->start = strtoull(buf, NULL, 10);
            }

            snprintf(path, sizeof(path),
                     "%s/contexts/0/targets/%zu/regions/%zu/end",
                     adapter->kdamond_path, t, r);
            if (sysfs_read(path, buf, sizeof(buf)) >= 0) {
                region->end = strtoull(buf, NULL, 10);
            }

            snprintf(path, sizeof(path),
                     "%s/contexts/0/targets/%zu/regions/%zu/nr_accesses",
                     adapter->kdamond_path, t, r);
            if (sysfs_read(path, buf, sizeof(buf)) >= 0) {
                region->nr_accesses = strtoul(buf, NULL, 10);
            }

            snprintf(path, sizeof(path),
                     "%s/contexts/0/targets/%zu/regions/%zu/age",
                     adapter->kdamond_path, t, r);
            if (sysfs_read(path, buf, sizeof(buf)) >= 0) {
                region->age = strtoul(buf, NULL, 10);
            }
        }
    }

    return CMAP_OK;
}

/*
 * Convert DAMON regions to CMAP events
 */
static void process_regions(damon_adapter_t *adapter)
{
    if (!adapter->columns) return;

    for (size_t t = 0; t < adapter->num_targets; t++) {
        damon_target_t *target = &adapter->targets[t];

        for (size_t r = 0; r < target->num_regions; r++) {
            damon_region_t *region = &target->regions[r];

            /* Skip cold regions */
            if (region->nr_accesses == 0) continue;

            /* Convert region to page events */
            uint64_t start_pfn = region->start >> CMAP_PAGE_SHIFT;
            uint64_t end_pfn = region->end >> CMAP_PAGE_SHIFT;

            /* For each page in region, create event */
            /* Note: For large regions, we sample instead of iterating all pages */
            uint64_t step = 1;
            if (end_pfn - start_pfn > 1000) {
                step = (end_pfn - start_pfn) / 100;  /* Sample ~100 pages */
            }

            for (uint64_t pfn = start_pfn; pfn < end_pfn; pfn += step) {
                cmap_event_t event = {
                    .pfn = pfn,
                    .count = region->nr_accesses,
                    .event_type = CMAP_SRC_DAMON,
                    .flags = 0
                };

                /* Merge into columns */
                cmap_merge_add(adapter->columns, event.pfn, event.count);

                if (adapter->stats) {
                    adapter->stats->ingest_events++;
                }
            }
        }
    }
}

/*
 * Reader thread: periodically reads DAMON data
 */
static void *damon_reader_thread(void *arg)
{
    damon_adapter_t *adapter = (damon_adapter_t *)arg;

    CMAP_LOG_INFO("DAMON reader thread started");

    while (adapter->running) {
        /* Sleep for aggregation interval */
        usleep(adapter->aggr_us);

        if (!adapter->running) break;

        pthread_mutex_lock(&adapter->lock);

        /* Read current region data */
        cmap_error_t err = read_regions_sysfs(adapter);
        if (err == CMAP_OK) {
            process_regions(adapter);
        }

        pthread_mutex_unlock(&adapter->lock);
    }

    CMAP_LOG_INFO("DAMON reader thread stopped");
    return NULL;
}

/*
 * Initialize DAMON adapter
 */
cmap_error_t cmap_damon_init(cmap_columns_t *columns, cmap_stats_t *stats)
{
    if (g_adapter) {
        return CMAP_ERR_ALREADY_INIT;
    }

    if (!cmap_damon_available()) {
        CMAP_LOG_ERROR("DAMON not available on this system");
        return CMAP_ERR_DAMON_UNAVAIL;
    }

    g_adapter = calloc(1, sizeof(damon_adapter_t));
    if (!g_adapter) {
        return CMAP_ERR_OUT_OF_MEMORY;
    }

    /* Set defaults */
    g_adapter->sample_us = DAMON_DEFAULT_SAMPLE_US;
    g_adapter->aggr_us = DAMON_DEFAULT_AGGR_US;
    g_adapter->update_us = DAMON_DEFAULT_UPDATE_US;
    g_adapter->min_region = DAMON_DEFAULT_MIN_REGION;
    g_adapter->max_region = DAMON_DEFAULT_MAX_REGION;

    g_adapter->columns = columns;
    g_adapter->stats = stats;

    /* Allocate targets array */
    g_adapter->targets = calloc(16, sizeof(damon_target_t));
    if (!g_adapter->targets) {
        free(g_adapter);
        g_adapter = NULL;
        return CMAP_ERR_OUT_OF_MEMORY;
    }

    pthread_mutex_init(&g_adapter->lock, NULL);

    /* Determine interface type */
    struct stat st;
    g_adapter->use_sysfs = (stat(DAMON_SYSFS_BASE, &st) == 0);

    /* Setup kdamond */
    cmap_error_t err;
    if (g_adapter->use_sysfs) {
        err = setup_kdamond_sysfs(g_adapter);
    } else {
        CMAP_LOG_WARN("Using legacy debugfs interface");
        err = CMAP_OK;  /* Debugfs setup would go here */
    }

    if (err != CMAP_OK) {
        pthread_mutex_destroy(&g_adapter->lock);
        free(g_adapter->targets);
        free(g_adapter);
        g_adapter = NULL;
        return err;
    }

    CMAP_LOG_INFO("DAMON adapter initialized (sysfs: %s)",
                  g_adapter->use_sysfs ? "yes" : "no");

    return CMAP_OK;
}

/*
 * Start DAMON monitoring
 */
cmap_error_t cmap_damon_start(void)
{
    if (!g_adapter) {
        return CMAP_ERR_NOT_INITIALIZED;
    }

    if (g_adapter->running) {
        return CMAP_ERR_ALREADY_INIT;
    }

    /* Start DAMON */
    char path[512];
    snprintf(path, sizeof(path), "%s/state", g_adapter->kdamond_path);

    if (sysfs_write(path, "on") < 0) {
        return CMAP_ERR_DAMON_UNAVAIL;
    }

    /* Start reader thread */
    g_adapter->running = true;
    if (pthread_create(&g_adapter->reader_thread, NULL,
                       damon_reader_thread, g_adapter) != 0) {
        g_adapter->running = false;
        sysfs_write(path, "off");
        return CMAP_ERR_SYSCALL;
    }

    CMAP_LOG_INFO("DAMON monitoring started");
    return CMAP_OK;
}

/*
 * Stop DAMON monitoring
 */
cmap_error_t cmap_damon_stop(void)
{
    if (!g_adapter || !g_adapter->running) {
        return CMAP_ERR_NOT_INITIALIZED;
    }

    g_adapter->running = false;
    pthread_join(g_adapter->reader_thread, NULL);

    /* Stop DAMON */
    char path[512];
    snprintf(path, sizeof(path), "%s/state", g_adapter->kdamond_path);
    sysfs_write(path, "off");

    CMAP_LOG_INFO("DAMON monitoring stopped");
    return CMAP_OK;
}

/*
 * Shutdown DAMON adapter
 */
void cmap_damon_shutdown(void)
{
    if (!g_adapter) return;

    if (g_adapter->running) {
        cmap_damon_stop();
    }

    /* Free targets and their regions */
    for (size_t t = 0; t < g_adapter->num_targets; t++) {
        free(g_adapter->targets[t].regions);
    }
    free(g_adapter->targets);

    /* Remove kdamond */
    sysfs_write(DAMON_NR_KDAMONDS, "0");

    pthread_mutex_destroy(&g_adapter->lock);
    free(g_adapter);
    g_adapter = NULL;

    CMAP_LOG_INFO("DAMON adapter shutdown");
}

/*
 * Configure DAMON parameters
 */
cmap_error_t cmap_damon_configure(uint64_t sample_us, uint64_t aggr_us,
                                   uint64_t update_us, uint64_t min_region,
                                   uint64_t max_region)
{
    if (!g_adapter) {
        return CMAP_ERR_NOT_INITIALIZED;
    }

    if (g_adapter->running) {
        return CMAP_ERR_BUSY;
    }

    g_adapter->sample_us = sample_us > 0 ? sample_us : DAMON_DEFAULT_SAMPLE_US;
    g_adapter->aggr_us = aggr_us > 0 ? aggr_us : DAMON_DEFAULT_AGGR_US;
    g_adapter->update_us = update_us > 0 ? update_us : DAMON_DEFAULT_UPDATE_US;
    g_adapter->min_region = min_region > 0 ? min_region : DAMON_DEFAULT_MIN_REGION;
    g_adapter->max_region = max_region > 0 ? max_region : DAMON_DEFAULT_MAX_REGION;

    /* Re-apply configuration */
    return setup_kdamond_sysfs(g_adapter);
}

/*
 * Get DAMON statistics
 */
void cmap_damon_get_stats(size_t *num_targets, size_t *num_regions,
                           uint64_t *total_accesses)
{
    if (!g_adapter) {
        if (num_targets) *num_targets = 0;
        if (num_regions) *num_regions = 0;
        if (total_accesses) *total_accesses = 0;
        return;
    }

    pthread_mutex_lock(&g_adapter->lock);

    if (num_targets) *num_targets = g_adapter->num_targets;

    size_t regions = 0;
    uint64_t accesses = 0;

    for (size_t t = 0; t < g_adapter->num_targets; t++) {
        regions += g_adapter->targets[t].num_regions;
        for (size_t r = 0; r < g_adapter->targets[t].num_regions; r++) {
            accesses += g_adapter->targets[t].regions[r].nr_accesses;
        }
    }

    if (num_regions) *num_regions = regions;
    if (total_accesses) *total_accesses = accesses;

    pthread_mutex_unlock(&g_adapter->lock);
}
