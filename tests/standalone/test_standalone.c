/*
 * CMAP - Standalone unit tests (Windows compatible)
 *
 * Tests core algorithms without Linux-specific dependencies.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <time.h>

/* ============================================================================
 * Minimal type definitions (copied from types.h)
 * ============================================================================ */

#define CMAP_PAGE_SHIFT 12

#define CMAP_MIN(a, b) ((a) < (b) ? (a) : (b))
#define CMAP_MAX(a, b) ((a) > (b) ? (a) : (b))

typedef enum {
    CMAP_TIER_HBM = 0,
    CMAP_TIER_DDR = 1,
    CMAP_TIER_CXL = 2,
} cmap_tier_t;

typedef enum {
    CMAP_OP_GE = 0,
    CMAP_OP_LE = 1,
    CMAP_OP_GT = 2,
    CMAP_OP_LT = 3,
    CMAP_OP_EQ = 4,
    CMAP_OP_NE = 5,
} cmap_pred_op_t;

/* ============================================================================
 * Test framework
 * ============================================================================ */

static int tests_run = 0;
static int tests_passed = 0;

#define TEST_ASSERT(cond, msg) do { \
    if (!(cond)) { \
        printf("  FAIL: %s\n", msg); \
        return 0; \
    } \
} while(0)

#define RUN_TEST(test_func) do { \
    tests_run++; \
    printf("Running %s...\n", #test_func); \
    if (test_func()) { \
        tests_passed++; \
        printf("  PASS\n"); \
    } \
} while(0)

/* ============================================================================
 * Bitset implementation (simplified, portable)
 * ============================================================================ */

typedef struct {
    uint64_t *bits;
    size_t num_bits;
    size_t num_words;
} bitset_t;

static int bitset_alloc(bitset_t *bs, size_t num_bits) {
    bs->num_bits = num_bits;
    bs->num_words = (num_bits + 63) / 64;
    bs->bits = (uint64_t *)calloc(bs->num_words, sizeof(uint64_t));
    return bs->bits != NULL;
}

static void bitset_free(bitset_t *bs) {
    free(bs->bits);
    bs->bits = NULL;
}

static void bitset_set(bitset_t *bs, size_t idx) {
    if (idx < bs->num_bits) {
        bs->bits[idx / 64] |= (1ULL << (idx % 64));
    }
}

static void bitset_clear(bitset_t *bs, size_t idx) {
    if (idx < bs->num_bits) {
        bs->bits[idx / 64] &= ~(1ULL << (idx % 64));
    }
}

static bool bitset_test(bitset_t *bs, size_t idx) {
    if (idx >= bs->num_bits) return false;
    return (bs->bits[idx / 64] & (1ULL << (idx % 64))) != 0;
}

static size_t bitset_popcount(bitset_t *bs) {
    size_t count = 0;
    for (size_t i = 0; i < bs->num_words; i++) {
#ifdef _MSC_VER
        count += __popcnt64(bs->bits[i]);
#else
        count += __builtin_popcountll(bs->bits[i]);
#endif
    }
    return count;
}

static void bitset_and(bitset_t *dst, const bitset_t *src) {
    size_t n = CMAP_MIN(dst->num_words, src->num_words);
    for (size_t i = 0; i < n; i++) {
        dst->bits[i] &= src->bits[i];
    }
}

static void bitset_or(bitset_t *dst, const bitset_t *src) {
    size_t n = CMAP_MIN(dst->num_words, src->num_words);
    for (size_t i = 0; i < n; i++) {
        dst->bits[i] |= src->bits[i];
    }
}

/* ============================================================================
 * Hash table for PFN lookup (simplified)
 * ============================================================================ */

#define HASH_SIZE 1024

typedef struct {
    uint64_t pfn;
    size_t idx;
    bool occupied;
} hash_entry_t;

typedef struct {
    hash_entry_t *entries;
    size_t capacity;
    size_t used;
} hash_table_t;

static uint64_t hash_pfn(uint64_t pfn, size_t capacity) {
    /* Simple multiplicative hash */
    return (pfn * 2654435761ULL) % capacity;
}

static int hash_init(hash_table_t *ht, size_t capacity) {
    ht->entries = (hash_entry_t *)calloc(capacity, sizeof(hash_entry_t));
    ht->capacity = capacity;
    ht->used = 0;
    return ht->entries != NULL;
}

static void hash_free(hash_table_t *ht) {
    free(ht->entries);
    ht->entries = NULL;
}

static int hash_insert(hash_table_t *ht, uint64_t pfn, size_t idx) {
    if (ht->used >= ht->capacity * 3 / 4) {
        return -1;  /* Too full */
    }

    uint64_t h = hash_pfn(pfn, ht->capacity);
    for (size_t i = 0; i < ht->capacity; i++) {
        size_t slot = (h + i) % ht->capacity;
        if (!ht->entries[slot].occupied) {
            ht->entries[slot].pfn = pfn;
            ht->entries[slot].idx = idx;
            ht->entries[slot].occupied = true;
            ht->used++;
            return 0;
        }
        if (ht->entries[slot].pfn == pfn) {
            return -2;  /* Duplicate */
        }
    }
    return -1;
}

static int hash_lookup(hash_table_t *ht, uint64_t pfn, size_t *idx) {
    uint64_t h = hash_pfn(pfn, ht->capacity);
    for (size_t i = 0; i < ht->capacity; i++) {
        size_t slot = (h + i) % ht->capacity;
        if (!ht->entries[slot].occupied) {
            return -1;  /* Not found */
        }
        if (ht->entries[slot].pfn == pfn) {
            *idx = ht->entries[slot].idx;
            return 0;
        }
    }
    return -1;
}

/* ============================================================================
 * Column store (simplified)
 * ============================================================================ */

typedef struct {
    uint32_t *count;
    uint32_t *idle;
    uint8_t *tier;
    hash_table_t pfn_map;
    size_t capacity;
    size_t used;
} columns_t;

static int columns_init(columns_t *cols, size_t capacity) {
    cols->count = (uint32_t *)calloc(capacity, sizeof(uint32_t));
    cols->idle = (uint32_t *)calloc(capacity, sizeof(uint32_t));
    cols->tier = (uint8_t *)calloc(capacity, sizeof(uint8_t));
    cols->capacity = capacity;
    cols->used = 0;

    if (!cols->count || !cols->idle || !cols->tier) {
        return -1;
    }

    if (!hash_init(&cols->pfn_map, capacity * 2)) {
        return -1;
    }

    return 0;
}

static void columns_free(columns_t *cols) {
    free(cols->count);
    free(cols->idle);
    free(cols->tier);
    hash_free(&cols->pfn_map);
}

static int columns_insert(columns_t *cols, uint64_t pfn, size_t *out_idx) {
    if (cols->used >= cols->capacity) {
        return -1;
    }

    size_t idx = cols->used;
    int err = hash_insert(&cols->pfn_map, pfn, idx);
    if (err != 0) {
        return err;
    }

    cols->used++;
    *out_idx = idx;
    return 0;
}

static int columns_lookup(columns_t *cols, uint64_t pfn, size_t *out_idx) {
    return hash_lookup(&cols->pfn_map, pfn, out_idx);
}

/* ============================================================================
 * Scan implementation (simplified, scalar)
 * ============================================================================ */

static size_t scan_ge_u32(const uint32_t *col, size_t len,
                           uint32_t threshold, bitset_t *result) {
    size_t matches = 0;
    for (size_t i = 0; i < len; i++) {
        if (col[i] >= threshold) {
            bitset_set(result, i);
            matches++;
        }
    }
    return matches;
}

static size_t scan_le_u32(const uint32_t *col, size_t len,
                           uint32_t threshold, bitset_t *result) {
    size_t matches = 0;
    for (size_t i = 0; i < len; i++) {
        if (col[i] <= threshold) {
            bitset_set(result, i);
            matches++;
        }
    }
    return matches;
}

static size_t scan_eq_u8(const uint8_t *col, size_t len,
                          uint8_t value, bitset_t *result) {
    size_t matches = 0;
    for (size_t i = 0; i < len; i++) {
        if (col[i] == value) {
            bitset_set(result, i);
            matches++;
        }
    }
    return matches;
}

/* ============================================================================
 * Tests
 * ============================================================================ */

static int test_bitset_basic(void) {
    bitset_t bs = {0};

    TEST_ASSERT(bitset_alloc(&bs, 200), "alloc should succeed");
    TEST_ASSERT(bs.num_bits == 200, "num_bits should be 200");
    TEST_ASSERT(bs.num_words == 4, "num_words should be 4");

    /* Test set/test */
    bitset_set(&bs, 0);
    bitset_set(&bs, 63);
    bitset_set(&bs, 64);
    bitset_set(&bs, 199);

    TEST_ASSERT(bitset_test(&bs, 0), "bit 0 should be set");
    TEST_ASSERT(bitset_test(&bs, 63), "bit 63 should be set");
    TEST_ASSERT(bitset_test(&bs, 64), "bit 64 should be set");
    TEST_ASSERT(bitset_test(&bs, 199), "bit 199 should be set");
    TEST_ASSERT(!bitset_test(&bs, 1), "bit 1 should not be set");
    TEST_ASSERT(!bitset_test(&bs, 62), "bit 62 should not be set");

    /* Test clear */
    bitset_clear(&bs, 63);
    TEST_ASSERT(!bitset_test(&bs, 63), "bit 63 should be cleared");

    /* Test popcount */
    TEST_ASSERT(bitset_popcount(&bs) == 3, "popcount should be 3");

    bitset_free(&bs);
    return 1;
}

static int test_bitset_and_or(void) {
    bitset_t a = {0}, b = {0};

    TEST_ASSERT(bitset_alloc(&a, 128), "alloc a should succeed");
    TEST_ASSERT(bitset_alloc(&b, 128), "alloc b should succeed");

    /* Set bits 0-63 in a */
    for (size_t i = 0; i < 64; i++) {
        bitset_set(&a, i);
    }

    /* Set bits 32-95 in b */
    for (size_t i = 32; i < 96; i++) {
        bitset_set(&b, i);
    }

    /* Test AND */
    bitset_t a_copy = {0};
    bitset_alloc(&a_copy, 128);
    memcpy(a_copy.bits, a.bits, a.num_words * sizeof(uint64_t));

    bitset_and(&a_copy, &b);
    TEST_ASSERT(bitset_popcount(&a_copy) == 32, "AND should have 32 bits");

    /* Test OR */
    bitset_t a_copy2 = {0};
    bitset_alloc(&a_copy2, 128);
    memcpy(a_copy2.bits, a.bits, a.num_words * sizeof(uint64_t));

    bitset_or(&a_copy2, &b);
    TEST_ASSERT(bitset_popcount(&a_copy2) == 96, "OR should have 96 bits");

    bitset_free(&a);
    bitset_free(&b);
    bitset_free(&a_copy);
    bitset_free(&a_copy2);
    return 1;
}

static int test_hash_table(void) {
    hash_table_t ht = {0};

    TEST_ASSERT(hash_init(&ht, 1024), "hash init should succeed");

    /* Insert entries */
    for (size_t i = 0; i < 500; i++) {
        uint64_t pfn = i * 17 + 1000;  /* Scattered PFNs */
        int err = hash_insert(&ht, pfn, i);
        TEST_ASSERT(err == 0, "insert should succeed");
    }

    TEST_ASSERT(ht.used == 500, "should have 500 entries");

    /* Lookup all entries */
    for (size_t i = 0; i < 500; i++) {
        uint64_t pfn = i * 17 + 1000;
        size_t idx;
        int err = hash_lookup(&ht, pfn, &idx);
        TEST_ASSERT(err == 0, "lookup should succeed");
        TEST_ASSERT(idx == i, "index should match");
    }

    /* Lookup non-existent */
    size_t idx;
    TEST_ASSERT(hash_lookup(&ht, 99999, &idx) != 0, "lookup should fail");

    /* Test duplicate rejection */
    TEST_ASSERT(hash_insert(&ht, 1000, 0) == -2, "duplicate should be rejected");

    hash_free(&ht);
    return 1;
}

static int test_columns(void) {
    columns_t cols = {0};

    TEST_ASSERT(columns_init(&cols, 1000) == 0, "columns init should succeed");

    /* Insert entries */
    for (size_t i = 0; i < 100; i++) {
        size_t idx;
        int err = columns_insert(&cols, (uint64_t)(i + 1000), &idx);
        TEST_ASSERT(err == 0, "insert should succeed");
        TEST_ASSERT(idx == i, "index should be sequential");

        /* Set values */
        cols.count[idx] = (uint32_t)(i % 100);
        cols.idle[idx] = (uint32_t)(i % 20);
        cols.tier[idx] = (uint8_t)(i % 3);
    }

    TEST_ASSERT(cols.used == 100, "should have 100 entries");

    /* Lookup and verify */
    for (size_t i = 0; i < 100; i++) {
        size_t idx;
        int err = columns_lookup(&cols, (uint64_t)(i + 1000), &idx);
        TEST_ASSERT(err == 0, "lookup should succeed");
        TEST_ASSERT(cols.count[idx] == i % 100, "count should match");
        TEST_ASSERT(cols.idle[idx] == i % 20, "idle should match");
        TEST_ASSERT(cols.tier[idx] == i % 3, "tier should match");
    }

    columns_free(&cols);
    return 1;
}

static int test_scan_ge(void) {
    columns_t cols = {0};
    bitset_t result = {0};

    TEST_ASSERT(columns_init(&cols, 100) == 0, "columns init");
    TEST_ASSERT(bitset_alloc(&result, 100), "bitset alloc");

    /* Setup data */
    for (size_t i = 0; i < 100; i++) {
        size_t idx;
        columns_insert(&cols, i + 1000, &idx);
        cols.count[idx] = (uint32_t)(i % 100);
    }

    /* Scan for count >= 50 */
    size_t matches = scan_ge_u32(cols.count, cols.used, 50, &result);

    /* Should match 50-99 = 50 entries */
    TEST_ASSERT(matches == 50, "should have 50 matches");
    TEST_ASSERT(bitset_popcount(&result) == 50, "popcount should be 50");

    /* Verify specific bits */
    TEST_ASSERT(!bitset_test(&result, 49), "bit 49 should not be set");
    TEST_ASSERT(bitset_test(&result, 50), "bit 50 should be set");
    TEST_ASSERT(bitset_test(&result, 99), "bit 99 should be set");

    columns_free(&cols);
    bitset_free(&result);
    return 1;
}

static int test_scan_combined(void) {
    columns_t cols = {0};
    bitset_t result1 = {0}, result2 = {0};

    TEST_ASSERT(columns_init(&cols, 100) == 0, "columns init");
    TEST_ASSERT(bitset_alloc(&result1, 100), "bitset1 alloc");
    TEST_ASSERT(bitset_alloc(&result2, 100), "bitset2 alloc");

    /* Setup: count = i%100, idle = i%20 */
    for (size_t i = 0; i < 100; i++) {
        size_t idx;
        columns_insert(&cols, i + 1000, &idx);
        cols.count[idx] = (uint32_t)(i % 100);
        cols.idle[idx] = (uint32_t)(i % 20);
    }

    /* Scan for count >= 50 */
    scan_ge_u32(cols.count, cols.used, 50, &result1);

    /* Scan for idle <= 5 */
    scan_le_u32(cols.idle, cols.used, 5, &result2);

    /* Combine with AND (hot pages: high count AND low idle) */
    bitset_and(&result1, &result2);

    /* count >= 50: indices 50-99
     * idle <= 5: i%20 <= 5 means indices where i%20 is 0,1,2,3,4,5
     *   In range 50-99: 50,51,52,53,54,55 (i%20 = 10,11,12,13,14,15) - NO
     *                   60,61,62,63,64,65 (i%20 = 0,1,2,3,4,5) - YES (6)
     *                   80,81,82,83,84,85 (i%20 = 0,1,2,3,4,5) - YES (6)
     * Total = 12 entries */
    size_t expected = 12;
    size_t actual = bitset_popcount(&result1);

    printf("    Combined scan: expected %zu, got %zu\n", expected, actual);
    TEST_ASSERT(actual == expected, "combined should match 12");

    columns_free(&cols);
    bitset_free(&result1);
    bitset_free(&result2);
    return 1;
}

static int test_scan_tier(void) {
    columns_t cols = {0};
    bitset_t result = {0};

    TEST_ASSERT(columns_init(&cols, 99) == 0, "columns init");
    TEST_ASSERT(bitset_alloc(&result, 99), "bitset alloc");

    /* Setup: tier cycles 0,1,2 */
    for (size_t i = 0; i < 99; i++) {
        size_t idx;
        columns_insert(&cols, i + 1000, &idx);
        cols.tier[idx] = (uint8_t)(i % 3);
    }

    /* Scan for tier == HBM (0) */
    size_t matches = scan_eq_u8(cols.tier, cols.used, CMAP_TIER_HBM, &result);

    /* 99 / 3 = 33 entries in HBM tier */
    TEST_ASSERT(matches == 33, "should have 33 HBM pages");

    columns_free(&cols);
    bitset_free(&result);
    return 1;
}

static int test_performance(void) {
    const size_t N = 100000;
    const int iterations = 100;

    columns_t cols = {0};
    bitset_t result = {0};

    TEST_ASSERT(columns_init(&cols, N) == 0, "columns init");
    TEST_ASSERT(bitset_alloc(&result, N), "bitset alloc");

    /* Setup data */
    for (size_t i = 0; i < N; i++) {
        size_t idx;
        columns_insert(&cols, i + 1000, &idx);
        cols.count[idx] = (uint32_t)((i * 7 + 13) % 100);
        cols.idle[idx] = (uint32_t)((i * 3 + 5) % 50);
    }

    clock_t start = clock();

    for (int iter = 0; iter < iterations; iter++) {
        memset(result.bits, 0, result.num_words * sizeof(uint64_t));
        scan_ge_u32(cols.count, cols.used, 50, &result);
    }

    clock_t end = clock();
    double elapsed_ms = (double)(end - start) / CLOCKS_PER_SEC * 1000;
    double per_scan_us = elapsed_ms * 1000 / iterations;
    double mpages_per_sec = (double)N * iterations / (elapsed_ms / 1000) / 1e6;

    printf("    Performance: %zu pages, %d iterations\n", N, iterations);
    printf("    Total: %.2f ms, Per scan: %.2f us\n", elapsed_ms, per_scan_us);
    printf("    Throughput: %.2f M pages/sec (scalar)\n", mpages_per_sec);

    columns_free(&cols);
    bitset_free(&result);
    return 1;
}

/* ============================================================================
 * Main
 * ============================================================================ */

int main(void) {
    printf("=================================================\n");
    printf("CMAP Standalone Tests (Windows Compatible)\n");
    printf("=================================================\n\n");

    RUN_TEST(test_bitset_basic);
    RUN_TEST(test_bitset_and_or);
    RUN_TEST(test_hash_table);
    RUN_TEST(test_columns);
    RUN_TEST(test_scan_ge);
    RUN_TEST(test_scan_combined);
    RUN_TEST(test_scan_tier);
    RUN_TEST(test_performance);

    printf("\n=================================================\n");
    printf("Results: %d/%d tests passed\n", tests_passed, tests_run);
    printf("=================================================\n");

    return (tests_passed == tests_run) ? 0 : 1;
}
