/*
 * CMAP - Scan engine unit tests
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
 * Helper: create test columns with known data
 */
static cmap_error_t create_test_columns(cmap_columns_t *cols, size_t n)
{
    cmap_error_t err = cmap_column_alloc(cols, n, 0);
    if (err != CMAP_OK) return err;

    for (size_t i = 0; i < n; i++) {
        size_t idx;
        err = cmap_column_insert(cols, (uint64_t)(i + 1000), &idx);
        if (err != CMAP_OK) return err;

        /* Set up test data pattern */
        cols->count[idx] = (uint32_t)(i % 100);     /* 0-99 repeating */
        cols->idle[idx] = (uint32_t)(i % 20);       /* 0-19 repeating */
        cols->tier[idx] = (uint8_t)(i % 3);         /* HBM, DDR, CXL cycling */
    }

    return CMAP_OK;
}

/*
 * Test basic scan with GE operator
 */
static int test_scan_ge(void)
{
    cmap_columns_t cols = {0};
    cmap_bitset_t result = {0};
    cmap_error_t err;

    err = create_test_columns(&cols, 100);
    TEST_ASSERT(err == CMAP_OK, "create_test_columns should succeed");

    /* Scan for count >= 50 */
    cmap_condition_t conds[1] = {
        { CMAP_COL_COUNT, CMAP_OP_GE, 50 }
    };
    cmap_predicate_t pred = {
        .conditions = conds,
        .num_conditions = 1,
        .is_or = false
    };

    err = cmap_scan_columns(&cols, &pred, &result, NULL);
    TEST_ASSERT(err == CMAP_OK, "scan should succeed");
    TEST_ASSERT(result.count_valid, "count should be valid");

    /* Should match entries where count >= 50 (i.e., i % 100 >= 50) */
    /* For i=0..99: matches 50..99 = 50 entries */
    TEST_ASSERT(result.num_set == 50, "should match 50 entries");

    free(result.bits);
    cmap_column_free(&cols);
    TEST_PASS("test_scan_ge");
    return 0;
}

/*
 * Test scan with LE operator
 */
static int test_scan_le(void)
{
    cmap_columns_t cols = {0};
    cmap_bitset_t result = {0};
    cmap_error_t err;

    err = create_test_columns(&cols, 100);
    TEST_ASSERT(err == CMAP_OK, "create_test_columns should succeed");

    /* Scan for idle <= 5 */
    cmap_condition_t conds[1] = {
        { CMAP_COL_IDLE, CMAP_OP_LE, 5 }
    };
    cmap_predicate_t pred = {
        .conditions = conds,
        .num_conditions = 1,
        .is_or = false
    };

    err = cmap_scan_columns(&cols, &pred, &result, NULL);
    TEST_ASSERT(err == CMAP_OK, "scan should succeed");

    /* idle cycles 0-19, so 0-5 appears 5 times per 20-cycle = 30 times in 100 */
    /* Actually 6 values (0,1,2,3,4,5) * 5 cycles = 30 */
    TEST_ASSERT(result.num_set == 30, "should match 30 entries");

    free(result.bits);
    cmap_column_free(&cols);
    TEST_PASS("test_scan_le");
    return 0;
}

/*
 * Test scan with AND condition
 */
static int test_scan_and(void)
{
    cmap_columns_t cols = {0};
    cmap_bitset_t result = {0};
    cmap_error_t err;

    err = create_test_columns(&cols, 100);
    TEST_ASSERT(err == CMAP_OK, "create_test_columns should succeed");

    /* Scan for count >= 50 AND idle <= 5 (hot pages) */
    cmap_condition_t conds[2] = {
        { CMAP_COL_COUNT, CMAP_OP_GE, 50 },
        { CMAP_COL_IDLE, CMAP_OP_LE, 5 }
    };
    cmap_predicate_t pred = {
        .conditions = conds,
        .num_conditions = 2,
        .is_or = false
    };

    err = cmap_scan_columns(&cols, &pred, &result, NULL);
    TEST_ASSERT(err == CMAP_OK, "scan should succeed");

    /* count >= 50: indices 50-99 (50 entries)
     * idle <= 5: indices where i%20 <= 5 (0-5, 20-25, 40-45, 60-65, 80-85)
     * Intersection: 50-55, 60-65, 80-85 = 18 entries */
    TEST_ASSERT(result.num_set == 18, "should match 18 entries");

    free(result.bits);
    cmap_column_free(&cols);
    TEST_PASS("test_scan_and");
    return 0;
}

/*
 * Test scan with EQ operator (tier)
 */
static int test_scan_eq(void)
{
    cmap_columns_t cols = {0};
    cmap_bitset_t result = {0};
    cmap_error_t err;

    err = create_test_columns(&cols, 99);  /* Divisible by 3 for clean tier distribution */
    TEST_ASSERT(err == CMAP_OK, "create_test_columns should succeed");

    /* Scan for tier == HBM */
    cmap_condition_t conds[1] = {
        { CMAP_COL_TIER, CMAP_OP_EQ, CMAP_TIER_HBM }
    };
    cmap_predicate_t pred = {
        .conditions = conds,
        .num_conditions = 1,
        .is_or = false
    };

    err = cmap_scan_columns(&cols, &pred, &result, NULL);
    TEST_ASSERT(err == CMAP_OK, "scan should succeed");

    /* tier cycles 0,1,2 so HBM(0) appears 33 times in 99 entries */
    TEST_ASSERT(result.num_set == 33, "should match 33 entries");

    free(result.bits);
    cmap_column_free(&cols);
    TEST_PASS("test_scan_eq");
    return 0;
}

/*
 * Test convenience scan functions
 */
static int test_scan_hot_cold(void)
{
    cmap_columns_t cols = {0};
    cmap_bitset_t result = {0};
    cmap_error_t err;

    err = create_test_columns(&cols, 100);
    TEST_ASSERT(err == CMAP_OK, "create_test_columns should succeed");

    /* Test hot page scan */
    err = cmap_scan_hot_pages(&cols, 50, 5, &result, NULL);
    TEST_ASSERT(err == CMAP_OK, "hot scan should succeed");
    TEST_ASSERT(result.num_set == 18, "hot scan should match 18 entries");

    /* Test cold page scan */
    memset(result.bits, 0, result.num_words * sizeof(uint64_t));
    err = cmap_scan_cold_pages(&cols, 15, &result, NULL);
    TEST_ASSERT(err == CMAP_OK, "cold scan should succeed");
    /* idle >= 15: i%20 >= 15 means 15,16,17,18,19 = 5 per cycle, 25 total */
    TEST_ASSERT(result.num_set == 25, "cold scan should match 25 entries");

    free(result.bits);
    cmap_column_free(&cols);
    TEST_PASS("test_scan_hot_cold");
    return 0;
}

/*
 * Test scan performance
 */
static int test_scan_performance(void)
{
    cmap_columns_t cols = {0};
    cmap_bitset_t result = {0};
    cmap_error_t err;
    cmap_stats_t stats = {0};
    const size_t N = 100000;
    const int iterations = 100;

    err = cmap_column_alloc(&cols, N, 0);
    TEST_ASSERT(err == CMAP_OK, "column_alloc should succeed");

    /* Set up random-ish data */
    for (size_t i = 0; i < N; i++) {
        size_t idx;
        err = cmap_column_insert(&cols, (uint64_t)(i + 1000), &idx);
        TEST_ASSERT(err == CMAP_OK, "insert should succeed");
        cols->count[idx] = (uint32_t)((i * 7 + 13) % 100);
        cols->idle[idx] = (uint32_t)((i * 3 + 5) % 50);
    }

    cmap_condition_t conds[2] = {
        { CMAP_COL_COUNT, CMAP_OP_GE, 50 },
        { CMAP_COL_IDLE, CMAP_OP_LE, 10 }
    };
    cmap_predicate_t pred = {
        .conditions = conds,
        .num_conditions = 2,
        .is_or = false
    };

    clock_t start = clock();

    for (int i = 0; i < iterations; i++) {
        if (result.bits) {
            memset(result.bits, 0, result.num_words * sizeof(uint64_t));
        }
        err = cmap_scan_columns(&cols, &pred, &result, &stats);
        TEST_ASSERT(err == CMAP_OK, "scan should succeed");
    }

    clock_t end = clock();
    double total_ms = (double)(end - start) / CLOCKS_PER_SEC * 1000;
    double per_scan_us = total_ms * 1000 / iterations;
    double pages_per_sec = (double)N * iterations / (total_ms / 1000);

    printf("  Performance: %zu pages, %d iterations\n", N, iterations);
    printf("    Total time: %.2f ms\n", total_ms);
    printf("    Per scan: %.2f us\n", per_scan_us);
    printf("    Throughput: %.2f M pages/sec\n", pages_per_sec / 1e6);
    printf("    Matches: %zu\n", result.num_set);

    free(result.bits);
    cmap_column_free(&cols);
    TEST_PASS("test_scan_performance");
    return 0;
}

/*
 * Test empty and edge cases
 */
static int test_scan_edge_cases(void)
{
    cmap_columns_t cols = {0};
    cmap_bitset_t result = {0};
    cmap_error_t err;

    err = cmap_column_alloc(&cols, 10, 0);
    TEST_ASSERT(err == CMAP_OK, "column_alloc should succeed");

    /* Test scan on empty columns */
    cmap_condition_t conds[1] = {
        { CMAP_COL_COUNT, CMAP_OP_GE, 0 }
    };
    cmap_predicate_t pred = {
        .conditions = conds,
        .num_conditions = 1,
        .is_or = false
    };

    err = cmap_scan_columns(&cols, &pred, &result, NULL);
    TEST_ASSERT(err == CMAP_OK, "scan on empty should succeed");
    TEST_ASSERT(result.num_set == 0, "empty scan should have 0 matches");

    /* Test invalid predicate (no conditions) */
    pred.num_conditions = 0;
    err = cmap_scan_columns(&cols, &pred, &result, NULL);
    TEST_ASSERT(err == CMAP_ERR_INVALID_PREDICATE, "invalid predicate should fail");

    /* Test NULL arguments */
    err = cmap_scan_columns(NULL, &pred, &result, NULL);
    TEST_ASSERT(err == CMAP_ERR_NULL_PTR, "NULL cols should fail");

    if (result.bits) free(result.bits);
    cmap_column_free(&cols);
    TEST_PASS("test_scan_edge_cases");
    return 0;
}

int main(void)
{
    int failures = 0;

    printf("Running scan tests...\n\n");

    failures += test_scan_ge();
    failures += test_scan_le();
    failures += test_scan_and();
    failures += test_scan_eq();
    failures += test_scan_hot_cold();
    failures += test_scan_performance();
    failures += test_scan_edge_cases();

    printf("\n");
    if (failures == 0) {
        printf("All scan tests passed!\n");
        return 0;
    } else {
        printf("%d tests failed!\n", failures);
        return 1;
    }
}
