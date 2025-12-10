/*
 * CMAP - NUMA topology and HBM detection
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <dirent.h>
#include <unistd.h>

#include <numa.h>
#include <numaif.h>

#include "cmap/cmap.h"

/* Internal NUMA info structure */
typedef struct cmap_numa_node_info {
    int node_id;
    uint64_t total_bytes;
    uint64_t free_bytes;
    bool is_hbm;            /* High Bandwidth Memory */
    bool is_cpu_attached;   /* Has CPUs attached */
    int distance_to_cpu;    /* NUMA distance to nearest CPU node */
} cmap_numa_node_info_t;

/* HBM detection heuristics */
#define HBM_MIN_BANDWIDTH_GBPS  200     /* HBM typically > 400 GB/s */
#define HBM_TYPICAL_SIZE_GB     16      /* HBM modules are typically 16-64 GB */
#define HBM_MAX_SIZE_GB         128

/*
 * Check if NUMA is available on this system
 */
bool cmap_numa_available(void)
{
    if (numa_available() < 0) {
        return false;
    }
    return true;
}

/*
 * Get total number of NUMA nodes
 */
int cmap_numa_num_nodes(void)
{
    if (!cmap_numa_available()) {
        return 1;  /* Single node assumed */
    }
    return numa_num_configured_nodes();
}

/*
 * Read node memory info from sysfs
 */
static int read_node_meminfo(int node, uint64_t *total, uint64_t *free_mem)
{
    char path[256];
    FILE *fp;
    char line[256];
    uint64_t mem_total = 0, mem_free = 0;

    snprintf(path, sizeof(path), "/sys/devices/system/node/node%d/meminfo", node);
    fp = fopen(path, "r");
    if (!fp) {
        return -1;
    }

    while (fgets(line, sizeof(line), fp)) {
        if (strstr(line, "MemTotal:")) {
            sscanf(line, "%*s %*d %*s %lu", &mem_total);
        } else if (strstr(line, "MemFree:")) {
            sscanf(line, "%*s %*d %*s %lu", &mem_free);
        }
    }
    fclose(fp);

    *total = mem_total * 1024;      /* Convert KB to bytes */
    *free_mem = mem_free * 1024;
    return 0;
}

/*
 * Check if a NUMA node has CPUs attached
 */
static bool node_has_cpus(int node)
{
    struct bitmask *cpus;
    bool has_cpus = false;
    int i;

    cpus = numa_allocate_cpumask();
    if (!cpus) {
        return false;
    }

    if (numa_node_to_cpus(node, cpus) == 0) {
        for (i = 0; i < numa_num_configured_cpus(); i++) {
            if (numa_bitmask_isbitset(cpus, i)) {
                has_cpus = true;
                break;
            }
        }
    }

    numa_free_cpumask(cpus);
    return has_cpus;
}

/*
 * Detect if a node is HBM based on heuristics
 *
 * HBM characteristics:
 * - No CPUs directly attached (memory-only node)
 * - Size typically 16-64 GB per stack
 * - Very low NUMA distance to CPU nodes (same package)
 *
 * On Xeon Max (Sapphire Rapids HBM):
 * - HBM nodes appear as separate NUMA nodes
 * - In Flat mode: both HBM and DDR visible as separate nodes
 * - In Cache mode: HBM transparent (not visible as NUMA node)
 */
static bool detect_hbm_node(int node, const int *distances, int num_nodes)
{
    uint64_t total, free_mem;
    uint64_t size_gb;
    bool has_cpus;
    int min_distance = 255;
    int i;

    /* Get memory size */
    if (read_node_meminfo(node, &total, &free_mem) < 0) {
        return false;
    }

    size_gb = total / (1024UL * 1024 * 1024);

    /* HBM is typically 16-128 GB */
    if (size_gb < 8 || size_gb > HBM_MAX_SIZE_GB) {
        return false;
    }

    /* HBM nodes don't have CPUs attached */
    has_cpus = node_has_cpus(node);
    if (has_cpus) {
        return false;
    }

    /* Check NUMA distance - HBM is very close to CPU (same die) */
    for (i = 0; i < num_nodes; i++) {
        if (i != node && node_has_cpus(i)) {
            int dist = distances[node * num_nodes + i];
            if (dist < min_distance) {
                min_distance = dist;
            }
        }
    }

    /* HBM distance to CPU is typically 10-20 (very close) */
    if (min_distance > 30) {
        return false;
    }

    return true;
}

/*
 * Detect HBM nodes in the system
 *
 * @param hbm_nodes     Output array for HBM node IDs
 * @param max_nodes     Maximum number of nodes to return
 * @return              Number of HBM nodes found
 */
int cmap_numa_detect_hbm(int *hbm_nodes, int max_nodes)
{
    int num_nodes;
    int *distances;
    int hbm_count = 0;
    int i;

    if (!cmap_numa_available()) {
        return 0;
    }

    num_nodes = numa_num_configured_nodes();
    if (num_nodes <= 1) {
        return 0;
    }

    /* Get NUMA distance matrix */
    distances = malloc(num_nodes * num_nodes * sizeof(int));
    if (!distances) {
        return 0;
    }

    for (i = 0; i < num_nodes; i++) {
        for (int j = 0; j < num_nodes; j++) {
            distances[i * num_nodes + j] = numa_distance(i, j);
        }
    }

    /* Check each node for HBM characteristics */
    for (i = 0; i < num_nodes && hbm_count < max_nodes; i++) {
        if (detect_hbm_node(i, distances, num_nodes)) {
            hbm_nodes[hbm_count++] = i;
        }
    }

    free(distances);
    return hbm_count;
}

/*
 * Get DDR (non-HBM) NUMA nodes with CPUs
 */
int cmap_numa_detect_ddr(int *ddr_nodes, int max_nodes)
{
    int num_nodes;
    int ddr_count = 0;
    int i;

    if (!cmap_numa_available()) {
        ddr_nodes[0] = 0;
        return 1;
    }

    num_nodes = numa_num_configured_nodes();

    for (i = 0; i < num_nodes && ddr_count < max_nodes; i++) {
        if (node_has_cpus(i)) {
            ddr_nodes[ddr_count++] = i;
        }
    }

    return ddr_count;
}

/*
 * Get memory info for a NUMA node
 */
int cmap_numa_node_memory(int node, uint64_t *total, uint64_t *free_mem)
{
    return read_node_meminfo(node, total, free_mem);
}

/*
 * Get the local NUMA node for current CPU
 */
int cmap_numa_local_node(void)
{
    if (!cmap_numa_available()) {
        return 0;
    }
    return numa_node_of_cpu(sched_getcpu());
}

/*
 * Get NUMA distance between two nodes
 */
int cmap_numa_distance(int node1, int node2)
{
    if (!cmap_numa_available()) {
        return (node1 == node2) ? 10 : 20;
    }
    return numa_distance(node1, node2);
}

/*
 * Allocate memory on a specific NUMA node
 *
 * Tries to use huge pages if available.
 */
void *cmap_numa_alloc(size_t size, int node)
{
    void *ptr;

    if (!cmap_numa_available() || node < 0) {
        /* Fall back to regular allocation */
        ptr = aligned_alloc(4096, size);
        return ptr;
    }

    /* Try to allocate on specified node */
    ptr = numa_alloc_onnode(size, node);
    if (!ptr) {
        CMAP_LOG_WARN("numa_alloc_onnode failed for node %d, size %zu", node, size);
        ptr = numa_alloc_local(size);
    }

    return ptr;
}

/*
 * Free NUMA-allocated memory
 */
void cmap_numa_free(void *ptr, size_t size)
{
    if (!ptr) return;

    if (cmap_numa_available()) {
        numa_free(ptr, size);
    } else {
        free(ptr);
    }
}

/*
 * Bind memory to a specific NUMA node using mbind
 */
int cmap_numa_mbind(void *ptr, size_t size, int node)
{
    unsigned long nodemask;
    int ret;

    if (!ptr || size == 0) {
        return CMAP_ERR_INVALID_ARG;
    }

    if (!cmap_numa_available() || node < 0) {
        return CMAP_OK;  /* No-op if NUMA not available */
    }

    nodemask = 1UL << node;
    ret = mbind(ptr, size, MPOL_BIND, &nodemask, sizeof(nodemask) * 8,
                MPOL_MF_MOVE | MPOL_MF_STRICT);

    if (ret < 0) {
        CMAP_LOG_WARN("mbind failed: %s", strerror(errno));
        return CMAP_ERR_MBIND_FAIL;
    }

    return CMAP_OK;
}

/*
 * Move pages to a specific NUMA node
 */
int cmap_numa_move_pages(void **pages, int count, int dest_node, int *status)
{
    int *nodes;
    int ret;
    int i;

    if (!pages || count <= 0) {
        return CMAP_ERR_INVALID_ARG;
    }

    nodes = malloc(count * sizeof(int));
    if (!nodes) {
        return CMAP_ERR_OUT_OF_MEMORY;
    }

    for (i = 0; i < count; i++) {
        nodes[i] = dest_node;
    }

    ret = numa_move_pages(0, count, pages, nodes, status, MPOL_MF_MOVE);

    free(nodes);

    if (ret < 0) {
        CMAP_LOG_WARN("numa_move_pages failed: %s", strerror(errno));
        return CMAP_ERR_MOVE_PAGES_FAIL;
    }

    return ret;  /* Returns number of pages that couldn't be moved */
}

/*
 * Print NUMA topology summary
 */
void cmap_numa_print_topology(void)
{
    int num_nodes;
    int hbm_nodes[CMAP_MAX_NUMA_NODES];
    int ddr_nodes[CMAP_MAX_NUMA_NODES];
    int hbm_count, ddr_count;
    int i;

    if (!cmap_numa_available()) {
        printf("NUMA: Not available\n");
        return;
    }

    num_nodes = numa_num_configured_nodes();
    hbm_count = cmap_numa_detect_hbm(hbm_nodes, CMAP_MAX_NUMA_NODES);
    ddr_count = cmap_numa_detect_ddr(ddr_nodes, CMAP_MAX_NUMA_NODES);

    printf("NUMA Topology:\n");
    printf("  Total nodes: %d\n", num_nodes);
    printf("  HBM nodes (%d):", hbm_count);
    for (i = 0; i < hbm_count; i++) {
        printf(" %d", hbm_nodes[i]);
    }
    printf("\n");

    printf("  DDR nodes (%d):", ddr_count);
    for (i = 0; i < ddr_count; i++) {
        printf(" %d", ddr_nodes[i]);
    }
    printf("\n");

    printf("\n  Per-node memory:\n");
    for (i = 0; i < num_nodes; i++) {
        uint64_t total, free_mem;
        if (read_node_meminfo(i, &total, &free_mem) == 0) {
            printf("    Node %d: %lu GB total, %lu GB free%s%s\n",
                   i,
                   total / (1024UL * 1024 * 1024),
                   free_mem / (1024UL * 1024 * 1024),
                   node_has_cpus(i) ? " [CPU]" : "",
                   detect_hbm_node(i, NULL, 0) ? " [HBM]" : "");
        }
    }
}
