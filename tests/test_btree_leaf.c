#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "btree.h"
#include "btree_format.h"
#include "pager.h"
#include "protocol.h"

static void fail_at(const char *expression, int line) {
    fprintf(stderr, "test_btree_leaf:%d: assertion failed: %s\n", line, expression);
    exit(EXIT_FAILURE);
}

#define CHECK(expression) do { if (!(expression)) fail_at(#expression, __LINE__); } while (0)

static void check_value(btree_t *tree, uint64_t hash, const uint8_t *key,
                        uint16_t key_len, const uint8_t *expected,
                        uint32_t expected_len) {
    uint8_t actual[MAX_VAL];
    uint32_t actual_len = 0;
    CHECK(btree_get(tree, hash, key, key_len, actual, &actual_len));
    CHECK(actual_len == expected_len);
    CHECK(memcmp(actual, expected, expected_len) == 0);
}

static int test_legacy_rejected_unchanged(const char *directory) {
    char path[256];
    int path_len = snprintf(path, sizeof(path), "%s/legacy.db", directory);
    CHECK(path_len > 0 && (size_t)path_len < sizeof(path));

    pager_t *pager = pager_open(path);
    CHECK(pager != NULL);
    uint8_t legacy_page[PAGE_SIZE];
    memset(legacy_page, 0xD3, sizeof(legacy_page));
    CHECK(pager_write_page(pager, 0, legacy_page) == 0);
    memset(legacy_page, 0x4B, sizeof(legacy_page));
    CHECK(pager_write_page(pager, 1, legacy_page) == 0);
    CHECK(pager_sync(pager) == 0);
    CHECK(pager_close(pager) == 0);

    pager = pager_open(path);
    CHECK(pager != NULL);
    uint8_t before[PAGE_SIZE];
    uint8_t before_root[PAGE_SIZE];
    CHECK(pager_read_page(pager, 0, before) == 0);
    CHECK(pager_read_page(pager, 1, before_root) == 0);
    CHECK(btree_open(pager) == NULL);
    uint8_t after[PAGE_SIZE];
    uint8_t after_root[PAGE_SIZE];
    CHECK(pager_read_page(pager, 0, after) == 0);
    CHECK(pager_read_page(pager, 1, after_root) == 0);
    CHECK(memcmp(before, after, sizeof(before)) == 0);
    CHECK(memcmp(before_root, after_root, sizeof(before_root)) == 0);
    CHECK(pager_close(pager) == 0);
    CHECK(unlink(path) == 0);
    return EXIT_SUCCESS;
}

static int test_root_page_from_metadata(const char *directory) {
    char path[256];
    int path_len = snprintf(path, sizeof(path), "%s/metadata-root.db", directory);
    CHECK(path_len > 0 && (size_t)path_len < sizeof(path));

    pager_t *pager = pager_open(path);
    CHECK(pager != NULL);
    uint8_t page[PAGE_SIZE];
    CHECK(btf_node_page_init(page, BTF_PAGE_LEAF, 0, 0) == 0);
    CHECK(pager_write_page(pager, 2, page) == 0);
    btf_metadata_t metadata = {.root_page_id = 2, .free_list_head = 0};
    CHECK(btf_metadata_encode(page, &metadata, 0) == 0);
    CHECK(pager_write_page(pager, 0, page) == 0);
    CHECK(pager_sync(pager) == 0);

    btree_t *tree = btree_open(pager);
    CHECK(tree != NULL && tree->root_page_id == 2);
    CHECK(btree_check(tree));
    free(tree);
    CHECK(pager_close(pager) == 0);
    CHECK(unlink(path) == 0);
    return EXIT_SUCCESS;
}

int main(void) {
    char directory[] = "/tmp/wpse-btree-leaf-XXXXXX";
    CHECK(mkdtemp(directory) != NULL);

    char path[256];
    int path_len = snprintf(path, sizeof(path), "%s/engine.db", directory);
    CHECK(path_len > 0 && (size_t)path_len < sizeof(path));
    pager_t *pager = pager_open(path);
    CHECK(pager != NULL);
    btree_t *tree = btree_open(pager);
    CHECK(tree != NULL);
    CHECK(tree->root_page_id == 1);

    static const uint8_t key_a[] = "collision-a";
    static const uint8_t key_b[] = "collision-b";
    static const uint8_t initial[] = "x";
    static const uint8_t grown[] = "0123456789abcdef";
    static const uint8_t shrunk[] = "ok";
    const uint64_t collision_hash = UINT64_C(0x9988776655443322);
    CHECK(btree_insert(tree, collision_hash, key_a, sizeof(key_a) - 1,
                       initial, sizeof(initial) - 1) == 0);
    CHECK(btree_insert(tree, collision_hash, key_b, sizeof(key_b) - 1,
                       grown, sizeof(grown) - 1) == 0);
    CHECK(btree_insert(tree, collision_hash, key_a, sizeof(key_a) - 1,
                       grown, sizeof(grown) - 1) == 0);
    CHECK(btree_insert(tree, collision_hash, key_a, sizeof(key_a) - 1,
                       shrunk, sizeof(shrunk) - 1) == 0);
    check_value(tree, collision_hash, key_a, sizeof(key_a) - 1,
                shrunk, sizeof(shrunk) - 1);
    check_value(tree, collision_hash, key_b, sizeof(key_b) - 1,
                grown, sizeof(grown) - 1);
    CHECK(btree_check(tree));

    uint32_t inserted = 0;
    uint32_t failed_index = 0;
    bool full = false;
    uint8_t page_before[PAGE_SIZE];
    uint8_t page_after[PAGE_SIZE];
    for (uint32_t index = 0; index < 1000; index++) {
        char key[24];
        int key_len = snprintf(key, sizeof(key), "fill-%04" PRIu32, index);
        CHECK(key_len > 0 && (size_t)key_len < sizeof(key));
        uint8_t value = (uint8_t)index;
        CHECK(pager_read_page(pager, tree->root_page_id, page_before) == 0);
        if (btree_insert(tree, UINT64_C(0x100000000) + index,
                         (const uint8_t *)key, (uint16_t)key_len, &value, 1) < 0) {
            failed_index = index;
            full = true;
            CHECK(pager_read_page(pager, tree->root_page_id, page_after) == 0);
            CHECK(memcmp(page_before, page_after, sizeof(page_before)) == 0);
            break;
        }
        inserted++;
    }
    CHECK(full && inserted > 0 && failed_index == inserted);

    CHECK(pager_read_page(pager, tree->root_page_id, page_before) == 0);
    static const uint8_t rejected_key[] = "must-not-be-partially-inserted";
    static const uint8_t rejected_value[] = "v";
    CHECK(btree_insert(tree, UINT64_C(0xFFFFFFFFFFFFFFF0), rejected_key,
                       sizeof(rejected_key) - 1, rejected_value,
                       sizeof(rejected_value) - 1) < 0);
    CHECK(pager_read_page(pager, tree->root_page_id, page_after) == 0);
    CHECK(memcmp(page_before, page_after, sizeof(page_before)) == 0);

    free(tree);
    CHECK(pager_close(pager) == 0);
    pager = pager_open(path);
    CHECK(pager != NULL);
    tree = btree_open(pager);
    CHECK(tree != NULL);
    check_value(tree, collision_hash, key_a, sizeof(key_a) - 1,
                shrunk, sizeof(shrunk) - 1);
    check_value(tree, collision_hash, key_b, sizeof(key_b) - 1,
                grown, sizeof(grown) - 1);
    CHECK(btree_check(tree));

    free(tree);
    CHECK(pager_close(pager) == 0);
    CHECK(unlink(path) == 0);
    CHECK(test_legacy_rejected_unchanged(directory) == EXIT_SUCCESS);
    CHECK(test_root_page_from_metadata(directory) == EXIT_SUCCESS);
    CHECK(rmdir(directory) == 0);
    puts("B-tree leaf operation tests passed");
    return EXIT_SUCCESS;
}
