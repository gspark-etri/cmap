/*
 * CMAP - Kernel-based migration helpers
 *
 * Additional utilities for move_pages and process_madvise.
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <sys/mman.h>
#include <numaif.h>

#include "cmap/cmap.h"

/*
 * Query current NUMA node for a set of pages
 */
int cmap_query_page_nodes(const uint64_t *pfns, size_t count, int *nodes)
{
    void **pages;
    int ret;

    if (!pfns || !nodes || count == 0) {
        return CMAP_ERR_INVALID_ARG;
    }

    pages = malloc(count * sizeof(void *));
    if (!pages) {
        return CMAP_ERR_OUT_OF_MEMORY;
    }

    for (size_t i = 0; i < count; i++) {
        pages[i] = CMAP_PFN_TO_ADDR(pfns[i]);
    }

    /* Query with NULL destination nodes */
    ret = move_pages(0, count, pages, NULL, nodes, 0);

    free(pages);

    if (ret < 0) {
        return CMAP_ERR_SYSCALL;
    }

    return CMAP_OK;
}

/*
 * Use madvise to mark pages as cold (for demotion hints)
 */
int cmap_madvise_cold(void *addr, size_t len)
{
#ifdef MADV_COLD
    if (madvise(addr, len, MADV_COLD) < 0) {
        CMAP_LOG_DEBUG("madvise MADV_COLD failed: %s", strerror(errno));
        return CMAP_ERR_SYSCALL;
    }
    return CMAP_OK;
#else
    (void)addr;
    (void)len;
    return CMAP_ERR_NOT_SUPPORTED;
#endif
}

/*
 * Use madvise to pageout pages
 */
int cmap_madvise_pageout(void *addr, size_t len)
{
#ifdef MADV_PAGEOUT
    if (madvise(addr, len, MADV_PAGEOUT) < 0) {
        CMAP_LOG_DEBUG("madvise MADV_PAGEOUT failed: %s", strerror(errno));
        return CMAP_ERR_SYSCALL;
    }
    return CMAP_OK;
#else
    (void)addr;
    (void)len;
    return CMAP_ERR_NOT_SUPPORTED;
#endif
}
