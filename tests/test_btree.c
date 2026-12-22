#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "btree.h"
#include "pager.h"
#include "protocol.h"

#define TEST_KEY_COUNT 10000U
#define TEST_MAX_VALUE 4096U

static void fail_at(const char *expression, int line) {
    fprintf(stderr, "test_btree:%d: assertion failed: %s\n", line, expression);
    exit(EXIT_FAILURE);
}

#define CHECK(expression) do { if (!(expression)) fail_at(#expression, __LINE__); } while (0)

static uint64_t test_hash(const uint8_t *key, uint16_t key_len) {
    uint64_t hash = UINT64_C(14695981039346656037);
    for (uint16_t index = 0; index < key_len; index++) {
        hash ^= key[index];
        hash *= UINT64_C(1099511628211);
    }
    return hash;
}

static void check_value(btree_t *tree, uint64_t hash, const uint8_t *key,
                        uint16_t key_len, const uint8_t *expected,
                        uint32_t expected_len) {
    uint8_t actual[TEST_MAX_VALUE];
    uint32_t actual_len = 0;
    CHECK(btree_get(tree, hash, key, key_len, actual, &actual_len) == BTREE_FOUND);
    CHECK(actual_len == expected_len);
    CHECK(memcmp(actual, expected, expected_len) == 0);
}

static void make_key(uint32_t index, uint8_t *key, uint16_t *key_len) {
    int length = snprintf((char *)key, 32, "tree-key-%05" PRIu32, index);
    CHECK(length > 0);
    *key_len = (uint16_t)length;
}

int main(void) {
    char directory[] = "/tmp/wpse-btree-test-XXXXXX";
    CHECK(mkdtemp(directory) != NULL);

    char database_path[256];
    int path_length = snprintf(database_path, sizeof(database_path), "%s/engine.db", directory);
    CHECK(path_length > 0 && (size_t)path_length < sizeof(database_path));

    pager_t *pager = pager_open(database_path);
    CHECK(pager != NULL);
    btree_t *tree = btree_open(pager);
    CHECK(tree != NULL);

    for (uint32_t index = 0; index < TEST_KEY_COUNT; index++) {
        uint8_t key[32];
        uint16_t key_len = 0;
        make_key(index, key, &key_len);
        uint32_t value = index;
        if (btree_insert(tree, test_hash(key, key_len), key, key_len,
                         (const uint8_t *)&value, sizeof(value)) != 0) {
            free(tree);
            CHECK(pager_close(pager) == 0);
            CHECK(unlink(database_path) == 0);
            CHECK(rmdir(directory) == 0);
            fprintf(stderr, "10k harness insert failed at index %" PRIu32 "\n", index);
            return EXIT_FAILURE;
        }
    }

    uint8_t long_keys[128][1024];
    for (uint32_t index = 0; index < 128; index++) {
        memset(long_keys[index], 'L', sizeof(long_keys[index]));
        long_keys[index][1020] = (uint8_t)(index >> 24);
        long_keys[index][1021] = (uint8_t)(index >> 16);
        long_keys[index][1022] = (uint8_t)(index >> 8);
        long_keys[index][1023] = (uint8_t)index;
        uint32_t value = index + 70000U;
        CHECK(btree_insert(tree, test_hash(long_keys[index], sizeof(long_keys[index])),
                           long_keys[index], sizeof(long_keys[index]),
                           (const uint8_t *)&value, sizeof(value)) == 0);
    }

    for (uint32_t index = 0; index < TEST_KEY_COUNT; index += 37) {
        uint8_t key[32];
        uint16_t key_len = 0;
        make_key(index, key, &key_len);
        uint32_t updated = UINT32_MAX - index;
        CHECK(btree_insert(tree, test_hash(key, key_len), key, key_len,
                           (const uint8_t *)&updated, sizeof(updated)) == 0);
    }

    static const uint8_t collision_key_a[] = "forced-collision-a";
    static const uint8_t collision_key_b[] = "forced-collision-b";
    static const uint8_t collision_value_a[] = "value-a";
    static const uint8_t collision_value_b[] = "value-b";
    const uint64_t forced_hash = UINT64_C(0x1122334455667788);
    CHECK(btree_insert(tree, forced_hash, collision_key_a, sizeof(collision_key_a) - 1,
                       collision_value_a, sizeof(collision_value_a) - 1) == 0);
    CHECK(btree_insert(tree, forced_hash, collision_key_b, sizeof(collision_key_b) - 1,
                       collision_value_b, sizeof(collision_value_b) - 1) == 0);

    CHECK(btree_check(tree));
    check_value(tree, forced_hash, collision_key_a, sizeof(collision_key_a) - 1,
                collision_value_a, sizeof(collision_value_a) - 1);
    check_value(tree, forced_hash, collision_key_b, sizeof(collision_key_b) - 1,
                collision_value_b, sizeof(collision_value_b) - 1);

    for (uint32_t index = 0; index < TEST_KEY_COUNT; index += 37) {
        uint8_t key[32];
        uint16_t key_len = 0;
        make_key(index, key, &key_len);
        uint32_t expected = UINT32_MAX - index;
        check_value(tree, test_hash(key, key_len), key, key_len,
                    (const uint8_t *)&expected, sizeof(expected));
    }

    free(tree);
    CHECK(pager_close(pager) == 0);

    pager = pager_open(database_path);
    CHECK(pager != NULL);
    tree = btree_open(pager);
    CHECK(tree != NULL);
    CHECK(btree_check(tree));

    for (uint32_t index = 0; index < TEST_KEY_COUNT; index++) {
        uint8_t key[32];
        uint16_t key_len = 0;
        make_key(index, key, &key_len);
        uint32_t expected = index % 37 == 0 ? UINT32_MAX - index : index;
        check_value(tree, test_hash(key, key_len), key, key_len,
                    (const uint8_t *)&expected, sizeof(expected));
    }
    for (uint32_t index = 0; index < 128; index++) {
        uint32_t expected = index + 70000U;
        check_value(tree, test_hash(long_keys[index], sizeof(long_keys[index])),
                    long_keys[index], sizeof(long_keys[index]),
                    (const uint8_t *)&expected, sizeof(expected));
    }
    check_value(tree, forced_hash, collision_key_a, sizeof(collision_key_a) - 1,
                collision_value_a, sizeof(collision_value_a) - 1);
    check_value(tree, forced_hash, collision_key_b, sizeof(collision_key_b) - 1,
                collision_value_b, sizeof(collision_value_b) - 1);

    uint8_t maximum_key[1024];
    memset(maximum_key, 'K', sizeof(maximum_key));
    uint8_t large_value[TEST_MAX_VALUE];
    for (uint32_t index = 0; index < sizeof(large_value); index++) {
        large_value[index] = (uint8_t)(index * 31U);
    }
    uint64_t maximum_key_hash = test_hash(maximum_key, sizeof(maximum_key));
    if (btree_insert(tree, maximum_key_hash, maximum_key, sizeof(maximum_key),
                     large_value, sizeof(large_value)) < 0) {
        free(tree);
        CHECK(pager_close(pager) == 0);
        CHECK(unlink(database_path) == 0);
        CHECK(rmdir(directory) == 0);
        fail_at("4096-byte value insert", __LINE__);
    }
    check_value(tree, maximum_key_hash, maximum_key, sizeof(maximum_key),
                large_value, sizeof(large_value));

    free(tree);
    CHECK(pager_close(pager) == 0);
    pager = pager_open(database_path);
    CHECK(pager != NULL);
    tree = btree_open(pager);
    CHECK(tree != NULL && btree_check(tree));
    check_value(tree, maximum_key_hash, maximum_key, sizeof(maximum_key),
                large_value, sizeof(large_value));

    free(tree);
    CHECK(pager_close(pager) == 0);
    CHECK(unlink(database_path) == 0);
    CHECK(rmdir(directory) == 0);
    puts("B-tree correctness tests passed");
    return EXIT_SUCCESS;
}
