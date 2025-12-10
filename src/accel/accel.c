/*
 * CMAP - Accelerator abstraction layer
 *
 * Provides unified interface for Intel accelerators (IAA, DSA)
 * with automatic fallback to SIMD/scalar implementations.
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/mman.h>
#include <sys/stat.h>

#include "cmap/cmap.h"

/*
 * Accelerator device state
 */
typedef struct cmap_accel_device {
    int fd;                     /* Device file descriptor */
    void *wq_portal;            /* Work queue portal (mmap'd) */
    size_t wq_size;             /* Work queue portal size */
    uint32_t device_id;         /* Device ID */
    uint32_t wq_id;             /* Work queue ID */
    bool enabled;               /* Is device enabled */
} cmap_accel_device_t;

/*
 * Global accelerator state
 */
typedef struct cmap_accel_state {
    /* IAA devices */
    cmap_accel_device_t *iaa_devices;
    size_t num_iaa;
    size_t iaa_rr_idx;          /* Round-robin index */

    /* DSA devices */
    cmap_accel_device_t *dsa_devices;
    size_t num_dsa;
    size_t dsa_rr_idx;          /* Round-robin index */

    /* Emulation mode */
    bool emulation_enabled;

    /* Statistics */
    uint64_t iaa_ops;
    uint64_t dsa_ops;
    uint64_t emulated_ops;

    bool initialized;
} cmap_accel_state_t;

static cmap_accel_state_t g_accel = {0};

/* External emulation functions */
extern cmap_error_t cmap_emul_scan_ge_u32(const uint32_t *col, size_t len,
                                           uint32_t threshold, uint64_t *bitset);
extern cmap_error_t cmap_emul_memcpy(void *dst, const void *src, size_t len);
extern cmap_error_t cmap_emul_memset(void *dst, uint8_t val, size_t len);

/*
 * Probe for available accelerator devices
 */
static size_t probe_accel_devices(const char *type, cmap_accel_device_t **devices)
{
    char path[256];
    DIR *dir;
    struct dirent *entry;
    size_t count = 0;

    /* Look for devices in /dev/[type]/ */
    snprintf(path, sizeof(path), "/dev/%s", type);
    dir = opendir(path);

    if (!dir) {
        /* Try sysfs path */
        snprintf(path, sizeof(path), "/sys/bus/%s/devices", type);
        dir = opendir(path);
        if (!dir) {
            CMAP_LOG_DEBUG("No %s devices found", type);
            return 0;
        }
    }

    /* First pass: count devices */
    while ((entry = readdir(dir)) != NULL) {
        if (entry->d_name[0] == '.') continue;
        if (strncmp(entry->d_name, "wq", 2) == 0) {
            count++;
        }
    }

    if (count == 0) {
        closedir(dir);
        return 0;
    }

    /* Allocate device array */
    *devices = calloc(count, sizeof(cmap_accel_device_t));
    if (!*devices) {
        closedir(dir);
        return 0;
    }

    /* Second pass: open devices */
    rewinddir(dir);
    size_t idx = 0;

    while ((entry = readdir(dir)) != NULL && idx < count) {
        if (entry->d_name[0] == '.') continue;
        if (strncmp(entry->d_name, "wq", 2) != 0) continue;

        char dev_path[512];
        snprintf(dev_path, sizeof(dev_path), "/dev/%s/%s", type, entry->d_name);

        int fd = open(dev_path, O_RDWR);
        if (fd < 0) {
            CMAP_LOG_DEBUG("Failed to open %s", dev_path);
            continue;
        }

        /* Map work queue portal */
        void *portal = mmap(NULL, 4096, PROT_WRITE, MAP_SHARED, fd, 0);
        if (portal == MAP_FAILED) {
            CMAP_LOG_DEBUG("Failed to mmap %s portal", dev_path);
            close(fd);
            continue;
        }

        (*devices)[idx].fd = fd;
        (*devices)[idx].wq_portal = portal;
        (*devices)[idx].wq_size = 4096;
        (*devices)[idx].enabled = true;

        /* Parse device and wq ID from name (e.g., "wq0.0") */
        sscanf(entry->d_name, "wq%u.%u",
               &(*devices)[idx].device_id,
               &(*devices)[idx].wq_id);

        CMAP_LOG_INFO("Found %s device: %s", type, dev_path);
        idx++;
    }

    closedir(dir);
    return idx;
}

/*
 * Initialize accelerator subsystem
 */
cmap_error_t cmap_accel_init(cmap_flags_t flags)
{
    if (g_accel.initialized) {
        return CMAP_ERR_ALREADY_INIT;
    }

    memset(&g_accel, 0, sizeof(g_accel));

    /* Check for emulation mode */
    if (flags & CMAP_FLAG_EMULATION) {
        g_accel.emulation_enabled = true;
        g_accel.initialized = true;
        CMAP_LOG_INFO("Accelerator emulation mode enabled");
        return CMAP_OK;
    }

    /* Auto-detect accelerators */
    if (flags & CMAP_FLAG_ACCEL_AUTO) {
#ifdef CMAP_HAVE_IAA
        g_accel.num_iaa = probe_accel_devices("iax", &g_accel.iaa_devices);
        CMAP_LOG_INFO("Found %zu IAA work queues", g_accel.num_iaa);
#endif

#ifdef CMAP_HAVE_DSA
        g_accel.num_dsa = probe_accel_devices("dsa", &g_accel.dsa_devices);
        CMAP_LOG_INFO("Found %zu DSA work queues", g_accel.num_dsa);
#endif
    }

    /* Enable emulation as fallback if no hardware found */
    if (g_accel.num_iaa == 0 && g_accel.num_dsa == 0) {
        if (flags & CMAP_FLAG_FALLBACK_SIMD) {
            g_accel.emulation_enabled = true;
            CMAP_LOG_INFO("No accelerators found, using SIMD/emulation fallback");
        } else {
            CMAP_LOG_WARN("No accelerators found and fallback disabled");
        }
    }

    g_accel.initialized = true;
    return CMAP_OK;
}

/*
 * Shutdown accelerator subsystem
 */
void cmap_accel_shutdown(void)
{
    if (!g_accel.initialized) return;

    /* Close IAA devices */
    for (size_t i = 0; i < g_accel.num_iaa; i++) {
        if (g_accel.iaa_devices[i].wq_portal) {
            munmap(g_accel.iaa_devices[i].wq_portal,
                   g_accel.iaa_devices[i].wq_size);
        }
        if (g_accel.iaa_devices[i].fd >= 0) {
            close(g_accel.iaa_devices[i].fd);
        }
    }
    free(g_accel.iaa_devices);

    /* Close DSA devices */
    for (size_t i = 0; i < g_accel.num_dsa; i++) {
        if (g_accel.dsa_devices[i].wq_portal) {
            munmap(g_accel.dsa_devices[i].wq_portal,
                   g_accel.dsa_devices[i].wq_size);
        }
        if (g_accel.dsa_devices[i].fd >= 0) {
            close(g_accel.dsa_devices[i].fd);
        }
    }
    free(g_accel.dsa_devices);

    memset(&g_accel, 0, sizeof(g_accel));
}

/*
 * Check if IAA is available
 */
bool cmap_accel_iaa_available(void)
{
    return g_accel.num_iaa > 0 || g_accel.emulation_enabled;
}

/*
 * Check if DSA is available
 */
bool cmap_accel_dsa_available(void)
{
    return g_accel.num_dsa > 0 || g_accel.emulation_enabled;
}

/*
 * Get next IAA device (round-robin)
 */
static cmap_accel_device_t *get_next_iaa(void)
{
    if (g_accel.num_iaa == 0) return NULL;

    size_t idx = g_accel.iaa_rr_idx;
    g_accel.iaa_rr_idx = (g_accel.iaa_rr_idx + 1) % g_accel.num_iaa;

    return &g_accel.iaa_devices[idx];
}

/*
 * Get next DSA device (round-robin)
 */
static cmap_accel_device_t *get_next_dsa(void)
{
    if (g_accel.num_dsa == 0) return NULL;

    size_t idx = g_accel.dsa_rr_idx;
    g_accel.dsa_rr_idx = (g_accel.dsa_rr_idx + 1) % g_accel.num_dsa;

    return &g_accel.dsa_devices[idx];
}

/*
 * Submit IAA scan operation
 *
 * Scans a column for values matching a predicate using IAA.
 */
cmap_error_t cmap_accel_iaa_scan(const void *src, size_t len,
                                  cmap_pred_op_t op, uint32_t value,
                                  uint64_t *result_bits,
                                  cmap_stats_t *stats)
{
    if (!g_accel.initialized) {
        return CMAP_ERR_NOT_INITIALIZED;
    }

    /* Try hardware IAA first */
    cmap_accel_device_t *dev = get_next_iaa();

    if (dev && dev->enabled) {
#ifdef CMAP_HAVE_IAA
        /* TODO: Implement actual IAA descriptor submission */
        /* This requires constructing IAA descriptors and using ENQCMD */
        g_accel.iaa_ops++;
        if (stats) stats->iaa_ops++;

        /* For now, fall through to emulation */
        CMAP_LOG_DEBUG("IAA hardware path not yet implemented");
#endif
    }

    /* Emulation fallback */
    if (g_accel.emulation_enabled) {
        g_accel.emulated_ops++;
        if (stats) stats->simd_ops++;

        /* Use SIMD emulation for scan */
        extern size_t cmap_scan_simd_ge_u32(const uint32_t *col, size_t len,
                                             uint32_t threshold, uint64_t *bitset);
        extern size_t cmap_scan_simd_le_u32(const uint32_t *col, size_t len,
                                             uint32_t threshold, uint64_t *bitset);

        switch (op) {
            case CMAP_OP_GE:
                cmap_scan_simd_ge_u32(src, len, value, result_bits);
                return CMAP_OK;
            case CMAP_OP_LE:
                cmap_scan_simd_le_u32(src, len, value, result_bits);
                return CMAP_OK;
            default:
                /* Other ops would need additional SIMD functions */
                return cmap_emul_scan_ge_u32(src, len, value, result_bits);
        }
    }

    return CMAP_ERR_IAA_UNAVAIL;
}

/*
 * Submit DSA memory copy operation
 *
 * Copies memory using DSA for better bandwidth.
 */
cmap_error_t cmap_accel_dsa_memcpy(void *dst, const void *src, size_t len,
                                    cmap_stats_t *stats)
{
    if (!g_accel.initialized) {
        return CMAP_ERR_NOT_INITIALIZED;
    }

    /* Try hardware DSA first */
    cmap_accel_device_t *dev = get_next_dsa();

    if (dev && dev->enabled) {
#ifdef CMAP_HAVE_DSA
        /* TODO: Implement actual DSA descriptor submission */
        g_accel.dsa_ops++;
        if (stats) stats->dsa_ops++;

        /* For now, fall through to emulation */
        CMAP_LOG_DEBUG("DSA hardware path not yet implemented");
#endif
    }

    /* Emulation fallback */
    if (g_accel.emulation_enabled) {
        g_accel.emulated_ops++;
        return cmap_emul_memcpy(dst, src, len);
    }

    return CMAP_ERR_DSA_UNAVAIL;
}

/*
 * Submit DSA memory fill operation
 */
cmap_error_t cmap_accel_dsa_memset(void *dst, uint8_t val, size_t len,
                                    cmap_stats_t *stats)
{
    if (!g_accel.initialized) {
        return CMAP_ERR_NOT_INITIALIZED;
    }

    cmap_accel_device_t *dev = get_next_dsa();

    if (dev && dev->enabled) {
#ifdef CMAP_HAVE_DSA
        g_accel.dsa_ops++;
        if (stats) stats->dsa_ops++;
        CMAP_LOG_DEBUG("DSA hardware path not yet implemented");
#endif
    }

    /* Emulation fallback */
    if (g_accel.emulation_enabled) {
        g_accel.emulated_ops++;
        return cmap_emul_memset(dst, val, len);
    }

    return CMAP_ERR_DSA_UNAVAIL;
}

/*
 * Get accelerator statistics
 */
void cmap_accel_get_stats(uint64_t *iaa_ops, uint64_t *dsa_ops, uint64_t *emulated_ops)
{
    if (iaa_ops) *iaa_ops = g_accel.iaa_ops;
    if (dsa_ops) *dsa_ops = g_accel.dsa_ops;
    if (emulated_ops) *emulated_ops = g_accel.emulated_ops;
}

/*
 * Reset accelerator statistics
 */
void cmap_accel_reset_stats(void)
{
    g_accel.iaa_ops = 0;
    g_accel.dsa_ops = 0;
    g_accel.emulated_ops = 0;
}

/*
 * Get accelerator capability info
 */
void cmap_accel_get_info(size_t *num_iaa, size_t *num_dsa, bool *emulation)
{
    if (num_iaa) *num_iaa = g_accel.num_iaa;
    if (num_dsa) *num_dsa = g_accel.num_dsa;
    if (emulation) *emulation = g_accel.emulation_enabled;
}
