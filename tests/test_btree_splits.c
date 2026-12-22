#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "btree.h"
#include "btree_format.h"

#define ORDER_KEY_COUNT 900U
#define LONG_KEY_COUNT 160U
#define KEY_BUFFER_SIZE 32U
#define MAX_VALUE 16U

static void fail_at(const char *expression, int line) {
    fprintf(stderr, "test_btree_splits:%d: assertion failed: %s\n", line, expression);
    exit(EXIT_FAILURE);
}

#define CHECK(expression) do { if (!(expression)) fail_at(#expression, __LINE__); } while (0)

typedef enum {
    INSERT_ASCENDING,
    INSERT_DESCENDING,
    INSERT_RANDOM
} insertion_order_t;

static void make_key(uint32_t index, uint8_t key[KEY_BUFFER_SIZE], uint16_t *key_len) {
    int length = snprintf((char *)key, KEY_BUFFER_SIZE, "split-key-%04" PRIu32, index);
    CHECK(length > 0 && (size_t)length < KEY_BUFFER_SIZE);
    *key_len = (uint16_t)length;
}

static void make_permutation(uint32_t order[ORDER_KEY_COUNT], insertion_order_t mode) {
    for (uint32_t index = 0; index < ORDER_KEY_COUNT; index++) order[index] = index;
    if (mode == INSERT_DESCENDING) {
        for (uint32_t index = 0; index < ORDER_KEY_COUNT / 2; index++) {
            uint32_t temporary = order[index];
            order[index] = order[ORDER_KEY_COUNT - index - 1];
            order[ORDER_KEY_COUNT - index - 1] = temporary;
        }
    } else if (mode == INSERT_RANDOM) {
        uint32_t random_state = UINT32_C(0x31415926);
        for (uint32_t index = ORDER_KEY_COUNT - 1; index > 0; index--) {
            random_state = random_state * UINT32_C(1664525) + UINT32_C(1013904223);
            uint32_t swap_index = random_state % (index + 1U);
            uint32_t temporary = order[index];
            order[index] = order[swap_index];
            order[swap_index] = temporary;
        }
    }
}

static void verify_small_set(btree_t *tree) {
    for (uint32_t index = 0; index < ORDER_KEY_COUNT; index++) {
        uint8_t key[KEY_BUFFER_SIZE];
        uint16_t key_len = 0;
        uint8_t value_out[MAX_VALUE];
        uint32_t value_len = 0;
        uint32_t expected = index ^ UINT32_C(0xA55A5AA5);
        make_key(index, key, &key_len);
        CHECK(btree_get(tree, index, key, key_len, value_out, &value_len) == BTREE_FOUND);
        CHECK(value_len == sizeof(expected));
        CHECK(memcmp(value_out, &expected, sizeof(expected)) == 0);
    }
}

static int run_order_case(const char *directory, insertion_order_t mode) {
    char path[256];
    int path_len = snprintf(path, sizeof(path), "%s/order-%d.db", directory, (int)mode);
    CHECK(path_len > 0 && (size_t)path_len < sizeof(path));
    uint32_t order[ORDER_KEY_COUNT];
    make_permutation(order, mode);

    pager_t *pager = pager_open(path);
    CHECK(pager != NULL);
    btree_t *tree = btree_open(pager);
    CHECK(tree != NULL);
    for (uint32_t position = 0; position < ORDER_KEY_COUNT; position++) {
        uint32_t index = order[position];
        uint8_t key[KEY_BUFFER_SIZE];
        uint16_t key_len = 0;
        uint32_t value = index ^ UINT32_C(0xA55A5AA5);
        make_key(index, key, &key_len);
        CHECK(btree_insert(tree, index, key, key_len,
                           (const uint8_t *)&value, sizeof(value)) == 0);
    }
    CHECK(btree_check(tree));
    free(tree);
    CHECK(pager_close(pager) == 0);

    pager = pager_open(path);
    CHECK(pager != NULL);
    tree = btree_open(pager);
    CHECK(tree != NULL);
    CHECK(btree_check(tree));
    verify_small_set(tree);
    free(tree);
    CHECK(pager_close(pager) == 0);
    CHECK(unlink(path) == 0);
    return EXIT_SUCCESS;
}

static int run_long_key_case(const char *directory) {
    char path[256];
    int path_len = snprintf(path, sizeof(path), "%s/long-keys.db", directory);
    CHECK(path_len > 0 && (size_t)path_len < sizeof(path));

    pager_t *pager = pager_open(path);
    CHECK(pager != NULL);
    btree_t *tree = btree_open(pager);
    CHECK(tree != NULL);
    uint8_t keys[LONG_KEY_COUNT][1024];
    for (uint32_t index = 0; index < LONG_KEY_COUNT; index++) {
        memset(keys[index], 'Q', sizeof(keys[index]));
        keys[index][1016] = (uint8_t)(index >> 24);
        keys[index][1017] = (uint8_t)(index >> 16);
        keys[index][1018] = (uint8_t)(index >> 8);
        keys[index][1019] = (uint8_t)index;
        uint32_t value = index + 90000U;
        CHECK(btree_insert(tree, index, keys[index], sizeof(keys[index]),
                           (const uint8_t *)&value, sizeof(value)) == 0);
    }
    CHECK(btree_check(tree));
    free(tree);
    CHECK(pager_close(pager) == 0);

    pager = pager_open(path);
    CHECK(pager != NULL);
    tree = btree_open(pager);
    CHECK(tree != NULL);
    CHECK(btree_check(tree));
    for (uint32_t index = 0; index < LONG_KEY_COUNT; index++) {
        uint8_t value_out[MAX_VALUE];
        uint32_t value_len = 0;
        uint32_t expected = index + 90000U;
        CHECK(btree_get(tree, index, keys[index], sizeof(keys[index]),
                        value_out, &value_len) == BTREE_FOUND);
        CHECK(value_len == sizeof(expected));
        CHECK(memcmp(value_out, &expected, sizeof(expected)) == 0);
    }

    uint8_t root_page[PAGE_SIZE];
    CHECK(pager_read_page(pager, tree->root_page_id, root_page) == 0);
    CHECK(root_page[4] == BTF_PAGE_INTERNAL);
    for (size_t byte = 0; byte < sizeof(tree->root_page_id); byte++) {
        root_page[32 + byte] = (uint8_t)(tree->root_page_id >> (56U - (unsigned int)(byte * 8U)));
    }
    CHECK(pager_write_page(pager, tree->root_page_id, root_page) == 0);
    CHECK(pager_sync(pager) == 0);
    uint8_t cycle_value[MAX_VALUE];
    uint32_t cycle_value_len = 0;
    CHECK(btree_get(tree, 0, keys[0], sizeof(keys[0]),
                    cycle_value, &cycle_value_len) == BTREE_ERROR);
    CHECK(!btree_check(tree));
    free(tree);
    CHECK(pager_close(pager) == 0);
    CHECK(unlink(path) == 0);
    return EXIT_SUCCESS;
}

static int run_growing_update_case(const char *directory) {
    char path[256];
    int path_len = snprintf(path, sizeof(path), "%s/growing-update.db", directory);
    CHECK(path_len > 0 && (size_t)path_len < sizeof(path));

    pager_t *pager = pager_open(path);
    CHECK(pager != NULL);
    btree_t *tree = btree_open(pager);
    CHECK(tree != NULL);
    uint8_t keys[144];
    for (uint32_t index = 0; index < 144; index++) {
        keys[index] = (uint8_t)(index + 1U);
        CHECK(btree_insert(tree, index, &keys[index], 1, NULL, 0) == 0);
    }

    static const uint8_t grown_value[MAX_VALUE] = {
        '0', '1', '2', '3', '4', '5', '6', '7',
        '8', '9', 'a', 'b', 'c', 'd', 'e', 'f'
    };
    CHECK(btree_insert(tree, 0, &keys[0], 1, grown_value, sizeof(grown_value)) == 0);
    int growing_update_result = btree_insert(tree, 1, &keys[1], 1,
                                              grown_value, sizeof(grown_value));
    if (growing_update_result < 0) perror("second growing update");
    CHECK(growing_update_result == 0);
    CHECK(btree_check(tree));
    for (uint32_t index = 0; index < 144; index++) {
        uint8_t value_out[MAX_VALUE];
        uint32_t value_len = 0;
        btree_result_t result = btree_get(tree, index, &keys[index], 1,
                                          value_out, &value_len);
        CHECK(result == BTREE_FOUND);
        if (index < 2) {
            CHECK(value_len == sizeof(grown_value));
            CHECK(memcmp(value_out, grown_value, sizeof(grown_value)) == 0);
        } else {
            CHECK(value_len == 0);
        }
    }

    free(tree);
    CHECK(pager_close(pager) == 0);
    pager = pager_open(path);
    CHECK(pager != NULL);
    tree = btree_open(pager);
    CHECK(tree != NULL && btree_check(tree));
    uint8_t value_out[MAX_VALUE];
    uint32_t value_len = 0;
    CHECK(btree_get(tree, 1, &keys[1], 1, value_out, &value_len) == BTREE_FOUND);
    CHECK(value_len == sizeof(grown_value));
    CHECK(memcmp(value_out, grown_value, sizeof(grown_value)) == 0);
    free(tree);
    CHECK(pager_close(pager) == 0);
    CHECK(unlink(path) == 0);
    return EXIT_SUCCESS;
}

int main(void) {
    char directory[] = "/tmp/wpse-btree-splits-XXXXXX";
    CHECK(mkdtemp(directory) != NULL);
    CHECK(run_order_case(directory, INSERT_ASCENDING) == EXIT_SUCCESS);
    CHECK(run_order_case(directory, INSERT_DESCENDING) == EXIT_SUCCESS);
    CHECK(run_order_case(directory, INSERT_RANDOM) == EXIT_SUCCESS);
    CHECK(run_growing_update_case(directory) == EXIT_SUCCESS);
    CHECK(run_long_key_case(directory) == EXIT_SUCCESS);
    CHECK(rmdir(directory) == 0);
    puts("B-tree split tests passed");
    return EXIT_SUCCESS;
}
