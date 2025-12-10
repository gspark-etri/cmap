/*
 * CMAP - TPP (Transparent Page Placement) Adapter
 *
 * Integrates with Linux TPP subsystem for tiered memory placement.
 * TPP uses hint faults to track page access and migrate pages between tiers.
 *
 * TPP sysfs interface: /sys/kernel/mm/numa/
 * TPP requires kernel 6.0+ with CONFIG_NUMA_BALANCING=y
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/stat.h>
#include <pthread.h>
#include <dirent.h>

#include "cmap/cmap.h"

/* TPP sysfs paths */
#define TPP_SYSFS_BASE          "/sys/kernel/mm/numa"
#define TPP_DEMOTION_ENABLED    TPP_SYSFS_BASE "/demotion_enabled"
#define TPP_PROMOTION_ENABLED   TPP_SYSFS_BASE "/promotion_rate_limit_MBps"

/* NUMA balancing sysfs */
#define NUMA_BALANCING_BASE     "/proc/sys/kernel"
#define NUMA_SCAN_DELAY         NUMA_BALANCING_BASE "/numa_balancing_scan_delay_ms"
#define NUMA_SCAN_PERIOD        NUMA_BALANCING_BASE "/numa_balancing_scan_period_min_ms"
#define NUMA_SCAN_PERIOD_MAX    NUMA_BALANCING_BASE "/numa_balancing_scan_period_max_ms"
#define NUMA_SCAN_SIZE          NUMA_BALANCING_BASE "/numa_balancing_scan_size_mb"

/* Memory tier sysfs (kernel 6.3+) */
#define MEMORY_TIER_BASE        "/sys/devices/system/memory_tiering"

/* vmstat for hint fault statistics */
#define VMSTAT_PATH             "/proc/vmstat"

/*
 * TPP statistics from vmstat
 */
typedef struct tpp_vmstat {
    uint64_t numa_hint_faults;
    uint64_t numa_hint_faults_local;
    uint64_t numa_pages_migrated;
    uint64_t pgpromote_success;
    uint64_t pgpromote_candidate;
    uint64_t pgdemote_kswapd;
    uint64_t pgdemote_direct;
} tpp_vmstat_t;

/*
 * Memory tier information
 */
typedef struct memory_tier {
    int tier_id;
    int node_ids[CMAP_MAX_NUMA_NODES];
    int num_nodes;
    uint64_t capacity_bytes;
    uint64_t free_bytes;
} memory_tier_t;

/*
 * TPP adapter state
 */
typedef struct tpp_adapter {
    /* Configuration */
    bool demotion_enabled;
    uint32_t promotion_rate_mbps;
    uint32_t scan_delay_ms;
    uint32_t scan_period_min_ms;
    uint32_t scan_period_max_ms;
    uint32_t scan_size_mb;

    /* Memory tier topology */
    memory_tier_t *tiers;
    size_t num_tiers;

    /* Statistics */
    tpp_vmstat_t prev_vmstat;
    tpp_vmstat_t curr_vmstat;
    uint64_t hint_faults_delta;
    uint64_t migrations_delta;

    /* CMAP connection */
    cmap_columns_t *columns;
    cmap_stats_t *stats;

    /* Monitor thread */
    pthread_t monitor_thread;
    bool running;
    uint32_t poll_interval_ms;

    pthread_mutex_t lock;
} tpp_adapter_t;

/* Global adapter instance */
static tpp_adapter_t *g_tpp = NULL;

/*
 * Write to sysfs/procfs file
 */
static int sys_write(const char *path, const char *value)
{
    int fd = open(path, O_WRONLY);
    if (fd < 0) return -1;

    ssize_t written = write(fd, value, strlen(value));
    close(fd);

    return written > 0 ? 0 : -1;
}

/*
 * Read integer from sysfs/procfs
 */
static int sys_read_int(const char *path, long *value)
{
    char buf[64];
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;

    ssize_t bytes = read(fd, buf, sizeof(buf) - 1);
    close(fd);

    if (bytes <= 0) return -1;

    buf[bytes] = '\0';
    *value = strtol(buf, NULL, 10);
    return 0;
}

/*
 * Check if TPP is available
 */
bool cmap_tpp_available(void)
{
    struct stat st;

    /* Check for TPP demotion support (kernel 5.18+) */
    if (stat(TPP_DEMOTION_ENABLED, &st) == 0) {
        return true;
    }

    /* Check for basic NUMA balancing */
    if (stat(NUMA_SCAN_DELAY, &st) == 0) {
        return true;
    }

    return false;
}

/*
 * Parse vmstat for TPP-related statistics
 */
static cmap_error_t read_vmstat(tpp_vmstat_t *vs)
{
    FILE *fp = fopen(VMSTAT_PATH, "r");
    if (!fp) {
        return CMAP_ERR_SYSCALL;
    }

    char line[256];
    memset(vs, 0, sizeof(*vs));

    while (fgets(line, sizeof(line), fp)) {
        char name[64];
        uint64_t value;

        if (sscanf(line, "%63s %lu", name, &value) != 2) {
            continue;
        }

        if (strcmp(name, "numa_hint_faults") == 0) {
            vs->numa_hint_faults = value;
        } else if (strcmp(name, "numa_hint_faults_local") == 0) {
            vs->numa_hint_faults_local = value;
        } else if (strcmp(name, "numa_pages_migrated") == 0) {
            vs->numa_pages_migrated = value;
        } else if (strcmp(name, "pgpromote_success") == 0) {
            vs->pgpromote_success = value;
        } else if (strcmp(name, "pgpromote_candidate") == 0) {
            vs->pgpromote_candidate = value;
        } else if (strcmp(name, "pgdemote_kswapd") == 0) {
            vs->pgdemote_kswapd = value;
        } else if (strcmp(name, "pgdemote_direct") == 0) {
            vs->pgdemote_direct = value;
        }
    }

    fclose(fp);
    return CMAP_OK;
}

/*
 * Detect memory tier topology
 */
static cmap_error_t detect_memory_tiers(tpp_adapter_t *adapter)
{
    /* Try new memory tiering sysfs (kernel 6.3+) */
    DIR *dir = opendir(MEMORY_TIER_BASE);
    if (dir) {
        struct dirent *entry;
        size_t tier_count = 0;

        /* First pass: count tiers */
        while ((entry = readdir(dir)) != NULL) {
            if (strncmp(entry->d_name, "memory_tier", 11) == 0) {
                tier_count++;
            }
        }

        if (tier_count > 0) {
            adapter->tiers = calloc(tier_count, sizeof(memory_tier_t));
            if (!adapter->tiers) {
                closedir(dir);
                return CMAP_ERR_OUT_OF_MEMORY;
            }

            /* Second pass: read tier info */
            rewinddir(dir);
            size_t idx = 0;

            while ((entry = readdir(dir)) != NULL && idx < tier_count) {
                if (strncmp(entry->d_name, "memory_tier", 11) != 0) continue;

                char path[512];
                char buf[256];

                /* Parse tier ID */
                sscanf(entry->d_name, "memory_tier%d", &adapter->tiers[idx].tier_id);

                /* Read nodes */
                snprintf(path, sizeof(path), "%s/%s/nodes",
                         MEMORY_TIER_BASE, entry->d_name);

                int fd = open(path, O_RDONLY);
                if (fd >= 0) {
                    ssize_t bytes = read(fd, buf, sizeof(buf) - 1);
                    close(fd);

                    if (bytes > 0) {
                        buf[bytes] = '\0';
                        /* Parse node list (e.g., "0-3" or "0,2,4") */
                        char *tok = strtok(buf, ",\n");
                        while (tok && adapter->tiers[idx].num_nodes < CMAP_MAX_NUMA_NODES) {
                            int node = atoi(tok);
                            adapter->tiers[idx].node_ids[adapter->tiers[idx].num_nodes++] = node;
                            tok = strtok(NULL, ",\n");
                        }
                    }
                }

                idx++;
            }

            adapter->num_tiers = idx;
        }

        closedir(dir);
    }

    /* Fallback: detect from NUMA topology */
    if (adapter->num_tiers == 0) {
        /* Assume 2 tiers: fast (node 0) and slow (others) */
        adapter->tiers = calloc(2, sizeof(memory_tier_t));
        if (!adapter->tiers) {
            return CMAP_ERR_OUT_OF_MEMORY;
        }

        adapter->tiers[0].tier_id = 0;  /* Fast tier (HBM) */
        adapter->tiers[0].node_ids[0] = 0;
        adapter->tiers[0].num_nodes = 1;

        adapter->tiers[1].tier_id = 1;  /* Slow tier (DDR/CXL) */
        adapter->tiers[1].node_ids[0] = 1;
        adapter->tiers[1].num_nodes = 1;

        adapter->num_tiers = 2;

        CMAP_LOG_WARN("Using fallback tier detection");
    }

    CMAP_LOG_INFO("Detected %zu memory tiers", adapter->num_tiers);
    return CMAP_OK;
}

/*
 * Monitor thread: track TPP activity
 */
static void *tpp_monitor_thread(void *arg)
{
    tpp_adapter_t *adapter = (tpp_adapter_t *)arg;

    CMAP_LOG_INFO("TPP monitor thread started");

    while (adapter->running) {
        usleep(adapter->poll_interval_ms * 1000);

        if (!adapter->running) break;

        pthread_mutex_lock(&adapter->lock);

        /* Save previous stats */
        adapter->prev_vmstat = adapter->curr_vmstat;

        /* Read current stats */
        if (read_vmstat(&adapter->curr_vmstat) == CMAP_OK) {
            /* Calculate deltas */
            adapter->hint_faults_delta =
                adapter->curr_vmstat.numa_hint_faults -
                adapter->prev_vmstat.numa_hint_faults;

            adapter->migrations_delta =
                adapter->curr_vmstat.numa_pages_migrated -
                adapter->prev_vmstat.numa_pages_migrated;

            /* Update CMAP stats if connected */
            if (adapter->stats) {
                adapter->stats->ingest_events += adapter->hint_faults_delta;
                adapter->stats->promotions_total +=
                    adapter->curr_vmstat.pgpromote_success -
                    adapter->prev_vmstat.pgpromote_success;
                adapter->stats->demotions_total +=
                    (adapter->curr_vmstat.pgdemote_kswapd -
                     adapter->prev_vmstat.pgdemote_kswapd) +
                    (adapter->curr_vmstat.pgdemote_direct -
                     adapter->prev_vmstat.pgdemote_direct);
            }
        }

        pthread_mutex_unlock(&adapter->lock);
    }

    CMAP_LOG_INFO("TPP monitor thread stopped");
    return NULL;
}

/*
 * Initialize TPP adapter
 */
cmap_error_t cmap_tpp_init(cmap_columns_t *columns, cmap_stats_t *stats)
{
    if (g_tpp) {
        return CMAP_ERR_ALREADY_INIT;
    }

    if (!cmap_tpp_available()) {
        CMAP_LOG_ERROR("TPP not available on this system");
        return CMAP_ERR_NOT_SUPPORTED;
    }

    g_tpp = calloc(1, sizeof(tpp_adapter_t));
    if (!g_tpp) {
        return CMAP_ERR_OUT_OF_MEMORY;
    }

    g_tpp->columns = columns;
    g_tpp->stats = stats;
    g_tpp->poll_interval_ms = 100;  /* 100ms default */

    pthread_mutex_init(&g_tpp->lock, NULL);

    /* Read current configuration */
    long val;
    if (sys_read_int(TPP_DEMOTION_ENABLED, &val) == 0) {
        g_tpp->demotion_enabled = (val != 0);
    }

    if (sys_read_int(NUMA_SCAN_DELAY, &val) == 0) {
        g_tpp->scan_delay_ms = (uint32_t)val;
    }

    if (sys_read_int(NUMA_SCAN_PERIOD, &val) == 0) {
        g_tpp->scan_period_min_ms = (uint32_t)val;
    }

    if (sys_read_int(NUMA_SCAN_PERIOD_MAX, &val) == 0) {
        g_tpp->scan_period_max_ms = (uint32_t)val;
    }

    if (sys_read_int(NUMA_SCAN_SIZE, &val) == 0) {
        g_tpp->scan_size_mb = (uint32_t)val;
    }

    /* Detect tier topology */
    cmap_error_t err = detect_memory_tiers(g_tpp);
    if (err != CMAP_OK) {
        pthread_mutex_destroy(&g_tpp->lock);
        free(g_tpp);
        g_tpp = NULL;
        return err;
    }

    /* Read initial vmstat */
    read_vmstat(&g_tpp->curr_vmstat);

    CMAP_LOG_INFO("TPP adapter initialized (demotion: %s)",
                  g_tpp->demotion_enabled ? "enabled" : "disabled");

    return CMAP_OK;
}

/*
 * Start TPP monitoring
 */
cmap_error_t cmap_tpp_start(void)
{
    if (!g_tpp) {
        return CMAP_ERR_NOT_INITIALIZED;
    }

    if (g_tpp->running) {
        return CMAP_ERR_ALREADY_INIT;
    }

    g_tpp->running = true;
    if (pthread_create(&g_tpp->monitor_thread, NULL,
                       tpp_monitor_thread, g_tpp) != 0) {
        g_tpp->running = false;
        return CMAP_ERR_SYSCALL;
    }

    CMAP_LOG_INFO("TPP monitoring started");
    return CMAP_OK;
}

/*
 * Stop TPP monitoring
 */
cmap_error_t cmap_tpp_stop(void)
{
    if (!g_tpp || !g_tpp->running) {
        return CMAP_ERR_NOT_INITIALIZED;
    }

    g_tpp->running = false;
    pthread_join(g_tpp->monitor_thread, NULL);

    CMAP_LOG_INFO("TPP monitoring stopped");
    return CMAP_OK;
}

/*
 * Shutdown TPP adapter
 */
void cmap_tpp_shutdown(void)
{
    if (!g_tpp) return;

    if (g_tpp->running) {
        cmap_tpp_stop();
    }

    free(g_tpp->tiers);
    pthread_mutex_destroy(&g_tpp->lock);
    free(g_tpp);
    g_tpp = NULL;

    CMAP_LOG_INFO("TPP adapter shutdown");
}

/*
 * Enable/disable TPP demotion
 */
cmap_error_t cmap_tpp_set_demotion(bool enable)
{
    if (!g_tpp) {
        return CMAP_ERR_NOT_INITIALIZED;
    }

    const char *val = enable ? "1" : "0";
    if (sys_write(TPP_DEMOTION_ENABLED, val) < 0) {
        return CMAP_ERR_SYSCALL;
    }

    g_tpp->demotion_enabled = enable;
    CMAP_LOG_INFO("TPP demotion %s", enable ? "enabled" : "disabled");

    return CMAP_OK;
}

/*
 * Set promotion rate limit
 */
cmap_error_t cmap_tpp_set_promotion_rate(uint32_t rate_mbps)
{
    if (!g_tpp) {
        return CMAP_ERR_NOT_INITIALIZED;
    }

    char buf[32];
    snprintf(buf, sizeof(buf), "%u", rate_mbps);

    if (sys_write(TPP_PROMOTION_ENABLED, buf) < 0) {
        return CMAP_ERR_SYSCALL;
    }

    g_tpp->promotion_rate_mbps = rate_mbps;
    CMAP_LOG_INFO("TPP promotion rate set to %u MB/s", rate_mbps);

    return CMAP_OK;
}

/*
 * Configure NUMA balancing scan parameters
 */
cmap_error_t cmap_tpp_configure_scan(uint32_t delay_ms, uint32_t period_min_ms,
                                      uint32_t period_max_ms, uint32_t size_mb)
{
    if (!g_tpp) {
        return CMAP_ERR_NOT_INITIALIZED;
    }

    char buf[32];

    if (delay_ms > 0) {
        snprintf(buf, sizeof(buf), "%u", delay_ms);
        if (sys_write(NUMA_SCAN_DELAY, buf) == 0) {
            g_tpp->scan_delay_ms = delay_ms;
        }
    }

    if (period_min_ms > 0) {
        snprintf(buf, sizeof(buf), "%u", period_min_ms);
        if (sys_write(NUMA_SCAN_PERIOD, buf) == 0) {
            g_tpp->scan_period_min_ms = period_min_ms;
        }
    }

    if (period_max_ms > 0) {
        snprintf(buf, sizeof(buf), "%u", period_max_ms);
        if (sys_write(NUMA_SCAN_PERIOD_MAX, buf) == 0) {
            g_tpp->scan_period_max_ms = period_max_ms;
        }
    }

    if (size_mb > 0) {
        snprintf(buf, sizeof(buf), "%u", size_mb);
        if (sys_write(NUMA_SCAN_SIZE, buf) == 0) {
            g_tpp->scan_size_mb = size_mb;
        }
    }

    CMAP_LOG_INFO("TPP scan config: delay=%ums, period=%u-%ums, size=%uMB",
                  g_tpp->scan_delay_ms, g_tpp->scan_period_min_ms,
                  g_tpp->scan_period_max_ms, g_tpp->scan_size_mb);

    return CMAP_OK;
}

/*
 * Get TPP statistics
 */
void cmap_tpp_get_stats(uint64_t *hint_faults, uint64_t *migrations,
                         uint64_t *promotions, uint64_t *demotions)
{
    if (!g_tpp) {
        if (hint_faults) *hint_faults = 0;
        if (migrations) *migrations = 0;
        if (promotions) *promotions = 0;
        if (demotions) *demotions = 0;
        return;
    }

    pthread_mutex_lock(&g_tpp->lock);

    if (hint_faults) *hint_faults = g_tpp->curr_vmstat.numa_hint_faults;
    if (migrations) *migrations = g_tpp->curr_vmstat.numa_pages_migrated;
    if (promotions) *promotions = g_tpp->curr_vmstat.pgpromote_success;
    if (demotions) {
        *demotions = g_tpp->curr_vmstat.pgdemote_kswapd +
                     g_tpp->curr_vmstat.pgdemote_direct;
    }

    pthread_mutex_unlock(&g_tpp->lock);
}

/*
 * Get tier information
 */
cmap_error_t cmap_tpp_get_tier_info(size_t tier_idx, int *tier_id,
                                     int *node_ids, size_t *num_nodes)
{
    if (!g_tpp) {
        return CMAP_ERR_NOT_INITIALIZED;
    }

    if (tier_idx >= g_tpp->num_tiers) {
        return CMAP_ERR_INVALID_ARG;
    }

    memory_tier_t *tier = &g_tpp->tiers[tier_idx];

    if (tier_id) *tier_id = tier->tier_id;
    if (num_nodes) *num_nodes = tier->num_nodes;
    if (node_ids) {
        memcpy(node_ids, tier->node_ids, tier->num_nodes * sizeof(int));
    }

    return CMAP_OK;
}

/*
 * Get number of memory tiers
 */
size_t cmap_tpp_get_num_tiers(void)
{
    return g_tpp ? g_tpp->num_tiers : 0;
}
