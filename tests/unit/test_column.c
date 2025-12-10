/*
 * CMAP - Column store unit tests
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <time.h>

#include "cmap/cmap.h"

#define TEST_ASSERT(cond, msg) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL: %s at %s:%d\n", msg, __FILE__, __LINE__); \
        return 1; \
    } \
} while(0)

#define TEST_PASS(name) printf("PASS: %s\n", name)

/*
 * Test column allocation
 */
static int test_column_alloc(void)
{
    cmap_columns_t cols = {0};
    cmap_error_t err;

    /* Allocate columns for 1000 pages */
    err = cmap_column_alloc(&cols, 1000, 0);  /* node 0 */
    TEST_ASSERT(err == CMAP_OK, "column_alloc should succeed");
    TEST_ASSERT(cols.capacity >= 1000, "capacity should be at least 1000");
    TEST_ASSERT(cols.used == 0, "used should be 0");
    TEST_ASSERT(cols.count != NULL, "count array should be allocated");
    TEST_ASSERT(cols.idle != NULL, "idle array should be allocated");
    TEST_ASSERT(cols.tier != NULL, "tier array should be allocated");

    cmap_column_free(&cols);
    TEST_ASSERT(cols.count == NULL, "count should be NULL after free");

    TEST_PASS("test_column_alloc");
    return 0;
}

/*
 * Test PFN insertion and lookup
 */
static int test_column_insert_lookup(void)
{
    cmap_columns_t cols = {0};
    cmap_error_t err;
    size_t idx;

    err = cmap_column_alloc(&cols, 100, 0);
    TEST_ASSERT(err == CMAP_OK, "column_alloc should succeed");

    /* Insert some PFNs */
    uint64_t pfns[] = {1000, 2000, 3000, 1500, 2500};
    for (size_t i = 0; i < 5; i++) {
        err = cmap_column_insert(&cols, pfns[i], &idx);
        TEST_ASSERT(err == CMAP_OK, "insert should succeed");
        TEST_ASSERT(idx < cols.capacity, "index should be valid");
    }

    TEST_ASSERT(cols.used == 5, "used should be 5");

    /* Lookup each PFN */
    for (size_t i = 0; i < 5; i++) {
        err = cmap_column_lookup(&cols, pfns[i], &idx);
        TEST_ASSERT(err == CMAP_OK, "lookup should succeed");
        TEST_ASSERT(cols.idx_to_pfn[idx] == pfns[i], "PFN should match");
    }

    /* Lookup non-existent PFN */
    err = cmap_column_lookup(&cols, 9999, &idx);
    TEST_ASSERT(err == CMAP_ERR_PFN_NOT_FOUND, "lookup should fail for non-existent");

    /* Try duplicate insert */
    err = cmap_column_insert(&cols, 1000, &idx);
    TEST_ASSERT(err == CMAP_ERR_PFN_EXISTS, "duplicate insert should fail");

    cmap_column_free(&cols);
    TEST_PASS("test_column_insert_lookup");
    return 0;
}

/*
 * Test column value updates
 */
static int test_column_update(void)
{
    cmap_columns_t cols = {0};
    cmap_error_t err;
    size_t idx;

    err = cmap_column_alloc(&cols, 100, 0);
    TEST_ASSERT(err == CMAP_OK, "column_alloc should succeed");

    /* Insert a PFN */
    err = cmap_column_insert(&cols, 12345, &idx);
    TEST_ASSERT(err == CMAP_OK, "insert should succeed");

    /* Initial values should be zero */
    TEST_ASSERT(cols.count[idx] == 0, "initial count should be 0");
    TEST_ASSERT(cols.idle[idx] == 0, "initial idle should be 0");
    TEST_ASSERT(cols.tier[idx] == 0, "initial tier should be 0");

    /* Update values */
    cols.count[idx] = 42;
    cols.idle[idx] = 5;
    cols.tier[idx] = CMAP_TIER_DDR;

    /* Verify lookup returns correct index */
    size_t lookup_idx;
    err = cmap_column_lookup(&cols, 12345, &lookup_idx);
    TEST_ASSERT(err == CMAP_OK, "lookup should succeed");
    TEST_ASSERT(lookup_idx == idx, "lookup index should match");
    TEST_ASSERT(cols.count[lookup_idx] == 42, "count should be 42");
    TEST_ASSERT(cols.tier[lookup_idx] == CMAP_TIER_DDR, "tier should be DDR");

    cmap_column_free(&cols);
    TEST_PASS("test_column_update");
    return 0;
}

/*
 * Test idle increment
 */
static int test_column_idle_increment(void)
{
    cmap_columns_t cols = {0};
    cmap_error_t err;
    size_t idx;

    err = cmap_column_alloc(&cols, 100, 0);
    TEST_ASSERT(err == CMAP_OK, "column_alloc should succeed");

    /* Insert some entries */
    for (uint64_t pfn = 100; pfn < 110; pfn++) {
        err = cmap_column_insert(&cols, pfn, &idx);
        TEST_ASSERT(err == CMAP_OK, "insert should succeed");
        cols.idle[idx] = (uint32_t)(pfn - 100);  /* Different initial values */
    }

    /* Increment all idle counters */
    cmap_column_increment_idle(&cols);

    /* Verify increments */
    for (uint64_t pfn = 100; pfn < 110; pfn++) {
        err = cmap_column_lookup(&cols, pfn, &idx);
        TEST_ASSERT(err == CMAP_OK, "lookup should succeed");
        TEST_ASSERT(cols.idle[idx] == (pfn - 100 + 1), "idle should be incremented");
    }

    cmap_column_free(&cols);
    TEST_PASS("test_column_idle_increment");
    return 0;
}

/*
 * Test decay operation
 */
static int test_column_decay(void)
{
    cmap_columns_t cols = {0};
    cmap_error_t err;
    size_t idx;

    err = cmap_column_alloc(&cols, 10, 0);
    TEST_ASSERT(err == CMAP_OK, "column_alloc should succeed");

    /* Insert entry with high count */
    err = cmap_column_insert(&cols, 1000, &idx);
    TEST_ASSERT(err == CMAP_OK, "insert should succeed");
    cols.count[idx] = 100;

    /* Apply 50% decay */
    cmap_column_decay(&cols, 0.5f);

    TEST_ASSERT(cols.count[idx] == 50, "count should be halved");

    /* Apply another decay */
    cmap_column_decay(&cols, 0.5f);
    TEST_ASSERT(cols.count[idx] == 25, "count should be 25");

    cmap_column_free(&cols);
    TEST_PASS("test_column_decay");
    return 0;
}

/*
 * Test large scale insertion
 */
static int test_column_scale(void)
{
    cmap_columns_t cols = {0};
    cmap_error_t err;
    size_t idx;
    const size_t N = 10000;

    clock_t start = clock();

    err = cmap_column_alloc(&cols, N, 0);
    TEST_ASSERT(err == CMAP_OK, "column_alloc should succeed");

    /* Insert N entries */
    for (size_t i = 0; i < N; i++) {
        uint64_t pfn = (uint64_t)(i * 17 + 1000);  /* Scattered PFNs */
        err = cmap_column_insert(&cols, pfn, &idx);
        TEST_ASSERT(err == CMAP_OK, "insert should succeed");
    }

    clock_t insert_done = clock();

    TEST_ASSERT(cols.used == N, "used should equal N");

    /* Lookup all entries */
    for (size_t i = 0; i < N; i++) {
        uint64_t pfn = (uint64_t)(i * 17 + 1000);
        err = cmap_column_lookup(&cols, pfn, &idx);
        TEST_ASSERT(err == CMAP_OK, "lookup should succeed");
    }

    clock_t lookup_done = clock();

    double insert_time = (double)(insert_done - start) / CLOCKS_PER_SEC * 1000;
    double lookup_time = (double)(lookup_done - insert_done) / CLOCKS_PER_SEC * 1000;

    printf("  Scale test: %zu entries, insert=%.2fms, lookup=%.2fms\n",
           N, insert_time, lookup_time);

    cmap_column_free(&cols);
    TEST_PASS("test_column_scale");
    return 0;
}

/*
 * Test tier statistics
 */
static int test_column_tier_stats(void)
{
    cmap_columns_t cols = {0};
    cmap_error_t err;
    size_t idx;

    err = cmap_column_alloc(&cols, 100, 0);
    TEST_ASSERT(err == CMAP_OK, "column_alloc should succeed");

    /* Insert entries with different tiers */
    for (uint64_t pfn = 0; pfn < 30; pfn++) {
        err = cmap_column_insert(&cols, pfn, &idx);
        TEST_ASSERT(err == CMAP_OK, "insert should succeed");

        if (pfn < 10) {
            cols.tier[idx] = CMAP_TIER_HBM;
        } else if (pfn < 20) {
            cols.tier[idx] = CMAP_TIER_DDR;
        } else {
            cols.tier[idx] = CMAP_TIER_CXL;
        }
    }

    /* Count pages per tier */
    size_t hbm_count = 0, ddr_count = 0, cxl_count = 0;
    for (size_t i = 0; i < cols.used; i++) {
        switch (cols.tier[i]) {
            case CMAP_TIER_HBM: hbm_count++; break;
            case CMAP_TIER_DDR: ddr_count++; break;
            case CMAP_TIER_CXL: cxl_count++; break;
            default: break;
        }
    }

    TEST_ASSERT(hbm_count == 10, "HBM count should be 10");
    TEST_ASSERT(ddr_count == 10, "DDR count should be 10");
    TEST_ASSERT(cxl_count == 10, "CXL count should be 10");

    cmap_column_free(&cols);
    TEST_PASS("test_column_tier_stats");
    return 0;
}

int main(void)
{
    int failures = 0;

    printf("Running column tests...\n\n");

    failures += test_column_alloc();
    failures += test_column_insert_lookup();
    failures += test_column_update();
    failures += test_column_idle_increment();
    failures += test_column_decay();
    failures += test_column_scale();
    failures += test_column_tier_stats();

    printf("\n");
    if (failures == 0) {
        printf("All column tests passed!\n");
        return 0;
    } else {
        printf("%d tests failed!\n", failures);
        return 1;
    }
}
