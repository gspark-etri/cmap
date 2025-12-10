/*
 * CMAP - HBM buffer management
 *
 * Handles allocation of memory buffers on HBM NUMA nodes,
 * with hugepage support and proper pinning.
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <sys/mman.h>
#include <unistd.h>

#include "cmap/cmap.h"

/* Forward declarations from numa.c */
extern void *cmap_numa_alloc(size_t size, int node);
extern void cmap_numa_free(void *ptr, size_t size);
extern int cmap_numa_mbind(void *ptr, size_t size, int node);

/* Hugepage size (2MB) */
#define HUGEPAGE_SIZE   (2 * 1024 * 1024)

/*
 * Check if hugepages are available
 */
bool cmap_hugepages_available(void)
{
    FILE *fp;
    char line[256];
    unsigned long nr_hugepages = 0;

    fp = fopen("/proc/sys/vm/nr_hugepages", "r");
    if (!fp) {
        return false;
    }

    if (fgets(line, sizeof(line), fp)) {
        nr_hugepages = strtoul(line, NULL, 10);
    }
    fclose(fp);

    return nr_hugepages > 0;
}

/*
 * Get available hugepage count
 */
size_t cmap_hugepages_free(void)
{
    FILE *fp;
    char line[256];
    unsigned long free_pages = 0;

    fp = fopen("/proc/meminfo", "r");
    if (!fp) {
        return 0;
    }

    while (fgets(line, sizeof(line), fp)) {
        if (strncmp(line, "HugePages_Free:", 15) == 0) {
            sscanf(line + 15, "%lu", &free_pages);
            break;
        }
    }
    fclose(fp);

    return (size_t)free_pages;
}

/*
 * Allocate buffer using hugepages
 *
 * @param size  Requested size (will be rounded up to hugepage boundary)
 * @param node  NUMA node to allocate on (-1 for any)
 * @return      Allocated buffer, or NULL on failure
 */
void *cmap_buffer_alloc_huge(size_t size, int node)
{
    void *ptr;
    size_t aligned_size;
    int flags;

    /* Round up to hugepage size */
    aligned_size = CMAP_ALIGN_UP(size, HUGEPAGE_SIZE);

    /* Try MAP_HUGETLB first */
    flags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_HUGETLB;

    ptr = mmap(NULL, aligned_size, PROT_READ | PROT_WRITE, flags, -1, 0);

    if (ptr == MAP_FAILED) {
        /* Fall back to regular pages */
        CMAP_LOG_WARN("Hugepage allocation failed, falling back to regular pages");
        flags = MAP_PRIVATE | MAP_ANONYMOUS;
        ptr = mmap(NULL, aligned_size, PROT_READ | PROT_WRITE, flags, -1, 0);

        if (ptr == MAP_FAILED) {
            CMAP_LOG_ERROR("mmap failed: %s", strerror(errno));
            return NULL;
        }
    } else {
        CMAP_LOG_DEBUG("Allocated %zu bytes using hugepages", aligned_size);
    }

    /* Bind to NUMA node if specified */
    if (node >= 0) {
        int err = cmap_numa_mbind(ptr, aligned_size, node);
        if (err != CMAP_OK) {
            CMAP_LOG_WARN("Failed to bind buffer to node %d", node);
            /* Continue anyway - allocation still succeeded */
        }
    }

    /* Touch pages to ensure allocation */
    memset(ptr, 0, aligned_size);

    return ptr;
}

/*
 * Allocate buffer on HBM node
 *
 * Tries hugepages first, then falls back to regular allocation.
 */
void *cmap_buffer_alloc_hbm(size_t size, int hbm_node)
{
    void *ptr;

    if (hbm_node < 0) {
        /* No HBM - just do regular allocation */
        ptr = aligned_alloc(4096, CMAP_ALIGN_UP(size, 4096));
        if (ptr) {
            memset(ptr, 0, size);
        }
        return ptr;
    }

    /* Try hugepages on HBM */
    if (cmap_hugepages_available()) {
        ptr = cmap_buffer_alloc_huge(size, hbm_node);
        if (ptr) {
            return ptr;
        }
    }

    /* Fall back to regular allocation on HBM */
    ptr = cmap_numa_alloc(CMAP_ALIGN_UP(size, 4096), hbm_node);
    if (ptr) {
        memset(ptr, 0, size);
    }

    return ptr;
}

/*
 * Free buffer allocated with cmap_buffer_alloc_*
 */
void cmap_buffer_free(void *ptr, size_t size)
{
    if (!ptr) return;

    /* Try munmap first (for mmap'd buffers) */
    size_t aligned_size = CMAP_ALIGN_UP(size, HUGEPAGE_SIZE);
    if (munmap(ptr, aligned_size) == 0) {
        return;
    }

    /* Fall back to numa_free or free */
    cmap_numa_free(ptr, CMAP_ALIGN_UP(size, 4096));
}

/*
 * Pin buffer to HBM using mbind
 *
 * Can be used to move an existing buffer to HBM.
 */
int cmap_buffer_pin_hbm(void *ptr, size_t size, int hbm_node)
{
    if (!ptr || size == 0) {
        return CMAP_ERR_INVALID_ARG;
    }

    if (hbm_node < 0) {
        return CMAP_ERR_HBM_NOT_FOUND;
    }

    return cmap_numa_mbind(ptr, size, hbm_node);
}

/*
 * Query buffer's actual NUMA location
 */
int cmap_buffer_get_node(void *ptr)
{
    int status = -1;

    if (!ptr) return -1;

    /* Use move_pages with NULL dest to query location */
    if (move_pages(0, 1, &ptr, NULL, &status, 0) < 0) {
        return -1;
    }

    return status;
}

/*
 * Prefetch buffer into cache
 *
 * Useful before scanning operations.
 */
void cmap_buffer_prefetch(const void *ptr, size_t size)
{
    if (!ptr || size == 0) return;

    const char *p = (const char *)ptr;
    const char *end = p + size;

    /* Prefetch in cache-line sized chunks */
    while (p < end) {
        __builtin_prefetch(p, 0, 3);  /* Read, high temporal locality */
        p += 64;  /* Cache line size */
    }
}

/*
 * Flush buffer from cache
 *
 * Useful after updates to ensure visibility.
 */
void cmap_buffer_flush(const void *ptr, size_t size)
{
    if (!ptr || size == 0) return;

#ifdef __x86_64__
    const char *p = (const char *)ptr;
    const char *end = p + size;

    while (p < end) {
        _mm_clflush(p);
        p += 64;
    }
    _mm_mfence();
#endif
}
