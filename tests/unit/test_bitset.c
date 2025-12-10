/*
 * CMAP - Bitset unit tests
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
 * Test bitset allocation
 */
static int test_bitset_alloc(void)
{
    cmap_bitset_t bs = {0};
    cmap_error_t err;

    /* Allocate for 100 bits */
    err = cmap_bitset_alloc(&bs, 100);
    TEST_ASSERT(err == CMAP_OK, "bitset_alloc should succeed");
    TEST_ASSERT(bs.num_bits == 100, "num_bits should be 100");
    TEST_ASSERT(bs.num_words == 2, "num_words should be 2 (ceil(100/64))");
    TEST_ASSERT(bs.bits != NULL, "bits should be allocated");
    TEST_ASSERT(bs.num_set == 0, "num_set should be 0");

    cmap_bitset_free(&bs);
    TEST_ASSERT(bs.bits == NULL, "bits should be NULL after free");

    /* Test edge case: exactly 64 bits */
    err = cmap_bitset_alloc(&bs, 64);
    TEST_ASSERT(err == CMAP_OK, "alloc 64 bits should succeed");
    TEST_ASSERT(bs.num_words == 1, "64 bits needs 1 word");
    cmap_bitset_free(&bs);

    /* Test edge case: 65 bits */
    err = cmap_bitset_alloc(&bs, 65);
    TEST_ASSERT(err == CMAP_OK, "alloc 65 bits should succeed");
    TEST_ASSERT(bs.num_words == 2, "65 bits needs 2 words");
    cmap_bitset_free(&bs);

    TEST_PASS("test_bitset_alloc");
    return 0;
}

/*
 * Test set and test operations
 */
static int test_bitset_set_test(void)
{
    cmap_bitset_t bs = {0};
    cmap_error_t err;

    err = cmap_bitset_alloc(&bs, 200);
    TEST_ASSERT(err == CMAP_OK, "bitset_alloc should succeed");

    /* Initially all bits should be clear */
    for (size_t i = 0; i < 200; i++) {
        TEST_ASSERT(!cmap_bitset_test(&bs, i), "bit should be clear initially");
    }

    /* Set some bits */
    cmap_bitset_set(&bs, 0);
    cmap_bitset_set(&bs, 63);
    cmap_bitset_set(&bs, 64);
    cmap_bitset_set(&bs, 127);
    cmap_bitset_set(&bs, 199);

    /* Test set bits */
    TEST_ASSERT(cmap_bitset_test(&bs, 0), "bit 0 should be set");
    TEST_ASSERT(cmap_bitset_test(&bs, 63), "bit 63 should be set");
    TEST_ASSERT(cmap_bitset_test(&bs, 64), "bit 64 should be set");
    TEST_ASSERT(cmap_bitset_test(&bs, 127), "bit 127 should be set");
    TEST_ASSERT(cmap_bitset_test(&bs, 199), "bit 199 should be set");

    /* Test clear bits */
    TEST_ASSERT(!cmap_bitset_test(&bs, 1), "bit 1 should be clear");
    TEST_ASSERT(!cmap_bitset_test(&bs, 62), "bit 62 should be clear");
    TEST_ASSERT(!cmap_bitset_test(&bs, 65), "bit 65 should be clear");
    TEST_ASSERT(!cmap_bitset_test(&bs, 198), "bit 198 should be clear");

    cmap_bitset_free(&bs);
    TEST_PASS("test_bitset_set_test");
    return 0;
}

/*
 * Test clear operation
 */
static int test_bitset_clear(void)
{
    cmap_bitset_t bs = {0};
    cmap_error_t err;

    err = cmap_bitset_alloc(&bs, 128);
    TEST_ASSERT(err == CMAP_OK, "bitset_alloc should succeed");

    /* Set all bits */
    for (size_t i = 0; i < 128; i++) {
        cmap_bitset_set(&bs, i);
    }

    /* Verify all set */
    for (size_t i = 0; i < 128; i++) {
        TEST_ASSERT(cmap_bitset_test(&bs, i), "bit should be set");
    }

    /* Clear some bits */
    cmap_bitset_clear(&bs, 0);
    cmap_bitset_clear(&bs, 64);
    cmap_bitset_clear(&bs, 127);

    TEST_ASSERT(!cmap_bitset_test(&bs, 0), "bit 0 should be clear");
    TEST_ASSERT(cmap_bitset_test(&bs, 1), "bit 1 should still be set");
    TEST_ASSERT(!cmap_bitset_test(&bs, 64), "bit 64 should be clear");
    TEST_ASSERT(cmap_bitset_test(&bs, 65), "bit 65 should still be set");
    TEST_ASSERT(!cmap_bitset_test(&bs, 127), "bit 127 should be clear");

    cmap_bitset_free(&bs);
    TEST_PASS("test_bitset_clear");
    return 0;
}

/*
 * Test popcount
 */
static int test_bitset_popcount(void)
{
    cmap_bitset_t bs = {0};
    cmap_error_t err;

    err = cmap_bitset_alloc(&bs, 1000);
    TEST_ASSERT(err == CMAP_OK, "bitset_alloc should succeed");

    /* Empty bitset */
    size_t count = cmap_bitset_popcount(&bs);
    TEST_ASSERT(count == 0, "empty bitset should have 0 bits set");

    /* Set every other bit */
    for (size_t i = 0; i < 1000; i += 2) {
        cmap_bitset_set(&bs, i);
    }

    count = cmap_bitset_popcount(&bs);
    TEST_ASSERT(count == 500, "should have 500 bits set");

    /* Set all bits */
    for (size_t i = 1; i < 1000; i += 2) {
        cmap_bitset_set(&bs, i);
    }

    count = cmap_bitset_popcount(&bs);
    TEST_ASSERT(count == 1000, "should have 1000 bits set");

    cmap_bitset_free(&bs);
    TEST_PASS("test_bitset_popcount");
    return 0;
}

/*
 * Test AND operation
 */
static int test_bitset_and(void)
{
    cmap_bitset_t a = {0}, b = {0};
    cmap_error_t err;

    err = cmap_bitset_alloc(&a, 128);
    TEST_ASSERT(err == CMAP_OK, "alloc a should succeed");

    err = cmap_bitset_alloc(&b, 128);
    TEST_ASSERT(err == CMAP_OK, "alloc b should succeed");

    /* Set bits 0-63 in a */
    for (size_t i = 0; i < 64; i++) {
        cmap_bitset_set(&a, i);
    }

    /* Set bits 32-95 in b */
    for (size_t i = 32; i < 96; i++) {
        cmap_bitset_set(&b, i);
    }

    /* AND: should have bits 32-63 */
    cmap_bitset_and(&a, &b);

    /* Check result */
    for (size_t i = 0; i < 32; i++) {
        TEST_ASSERT(!cmap_bitset_test(&a, i), "bits 0-31 should be clear");
    }
    for (size_t i = 32; i < 64; i++) {
        TEST_ASSERT(cmap_bitset_test(&a, i), "bits 32-63 should be set");
    }
    for (size_t i = 64; i < 128; i++) {
        TEST_ASSERT(!cmap_bitset_test(&a, i), "bits 64-127 should be clear");
    }

    size_t count = cmap_bitset_popcount(&a);
    TEST_ASSERT(count == 32, "AND should result in 32 bits");

    cmap_bitset_free(&a);
    cmap_bitset_free(&b);
    TEST_PASS("test_bitset_and");
    return 0;
}

/*
 * Test OR operation
 */
static int test_bitset_or(void)
{
    cmap_bitset_t a = {0}, b = {0};
    cmap_error_t err;

    err = cmap_bitset_alloc(&a, 128);
    TEST_ASSERT(err == CMAP_OK, "alloc a should succeed");

    err = cmap_bitset_alloc(&b, 128);
    TEST_ASSERT(err == CMAP_OK, "alloc b should succeed");

    /* Set bits 0-31 in a */
    for (size_t i = 0; i < 32; i++) {
        cmap_bitset_set(&a, i);
    }

    /* Set bits 64-95 in b */
    for (size_t i = 64; i < 96; i++) {
        cmap_bitset_set(&b, i);
    }

    /* OR: should have bits 0-31 and 64-95 */
    cmap_bitset_or(&a, &b);

    for (size_t i = 0; i < 32; i++) {
        TEST_ASSERT(cmap_bitset_test(&a, i), "bits 0-31 should be set");
    }
    for (size_t i = 32; i < 64; i++) {
        TEST_ASSERT(!cmap_bitset_test(&a, i), "bits 32-63 should be clear");
    }
    for (size_t i = 64; i < 96; i++) {
        TEST_ASSERT(cmap_bitset_test(&a, i), "bits 64-95 should be set");
    }
    for (size_t i = 96; i < 128; i++) {
        TEST_ASSERT(!cmap_bitset_test(&a, i), "bits 96-127 should be clear");
    }

    size_t count = cmap_bitset_popcount(&a);
    TEST_ASSERT(count == 64, "OR should result in 64 bits");

    cmap_bitset_free(&a);
    cmap_bitset_free(&b);
    TEST_PASS("test_bitset_or");
    return 0;
}

/*
 * Test iteration
 */
static int test_bitset_iterate(void)
{
    cmap_bitset_t bs = {0};
    cmap_error_t err;

    err = cmap_bitset_alloc(&bs, 256);
    TEST_ASSERT(err == CMAP_OK, "bitset_alloc should succeed");

    /* Set specific bits */
    size_t set_bits[] = {0, 5, 63, 64, 100, 127, 128, 200, 255};
    size_t num_set = sizeof(set_bits) / sizeof(set_bits[0]);

    for (size_t i = 0; i < num_set; i++) {
        cmap_bitset_set(&bs, set_bits[i]);
    }

    /* Iterate and collect results */
    size_t found[20];
    size_t found_count = 0;
    ssize_t pos = -1;

    while ((pos = cmap_bitset_next(&bs, pos)) >= 0 && found_count < 20) {
        found[found_count++] = (size_t)pos;
    }

    TEST_ASSERT(found_count == num_set, "should find all set bits");

    for (size_t i = 0; i < num_set; i++) {
        TEST_ASSERT(found[i] == set_bits[i], "found bits should match");
    }

    cmap_bitset_free(&bs);
    TEST_PASS("test_bitset_iterate");
    return 0;
}

/*
 * Test SIMD popcount performance
 */
static int test_bitset_popcount_performance(void)
{
    cmap_bitset_t bs = {0};
    cmap_error_t err;
    const size_t N = 1000000;  /* 1M bits */
    const int iterations = 1000;

    err = cmap_bitset_alloc(&bs, N);
    TEST_ASSERT(err == CMAP_OK, "bitset_alloc should succeed");

    /* Set ~50% of bits */
    for (size_t i = 0; i < N; i += 2) {
        cmap_bitset_set(&bs, i);
    }

    clock_t start = clock();
    size_t count = 0;

    for (int i = 0; i < iterations; i++) {
        count = cmap_bitset_popcount(&bs);
    }

    clock_t end = clock();
    double total_ms = (double)(end - start) / CLOCKS_PER_SEC * 1000;
    double per_op_us = total_ms * 1000 / iterations;
    double bits_per_sec = (double)N * iterations / (total_ms / 1000);

    printf("  Popcount performance: %zu bits, %d iterations\n", N, iterations);
    printf("    Total time: %.2f ms\n", total_ms);
    printf("    Per popcount: %.2f us\n", per_op_us);
    printf("    Throughput: %.2f G bits/sec\n", bits_per_sec / 1e9);
    printf("    Result: %zu (expected ~%zu)\n", count, N/2);

    TEST_ASSERT(count == N/2, "popcount should be N/2");

    cmap_bitset_free(&bs);
    TEST_PASS("test_bitset_popcount_performance");
    return 0;
}

/*
 * Test clear all operation
 */
static int test_bitset_clear_all(void)
{
    cmap_bitset_t bs = {0};
    cmap_error_t err;

    err = cmap_bitset_alloc(&bs, 256);
    TEST_ASSERT(err == CMAP_OK, "bitset_alloc should succeed");

    /* Set all bits */
    for (size_t i = 0; i < 256; i++) {
        cmap_bitset_set(&bs, i);
    }

    TEST_ASSERT(cmap_bitset_popcount(&bs) == 256, "all bits should be set");

    /* Clear all */
    cmap_bitset_clear_all(&bs);

    TEST_ASSERT(cmap_bitset_popcount(&bs) == 0, "all bits should be clear");

    /* Verify each bit */
    for (size_t i = 0; i < 256; i++) {
        TEST_ASSERT(!cmap_bitset_test(&bs, i), "each bit should be clear");
    }

    cmap_bitset_free(&bs);
    TEST_PASS("test_bitset_clear_all");
    return 0;
}

int main(void)
{
    int failures = 0;

    printf("Running bitset tests...\n\n");

    failures += test_bitset_alloc();
    failures += test_bitset_set_test();
    failures += test_bitset_clear();
    failures += test_bitset_popcount();
    failures += test_bitset_and();
    failures += test_bitset_or();
    failures += test_bitset_iterate();
    failures += test_bitset_popcount_performance();
    failures += test_bitset_clear_all();

    printf("\n");
    if (failures == 0) {
        printf("All bitset tests passed!\n");
        return 0;
    } else {
        printf("%d tests failed!\n", failures);
        return 1;
    }
}
