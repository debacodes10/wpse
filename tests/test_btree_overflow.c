#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "btree.h"
#include "btree_format.h"
#include "pager.h"

#define CHECK(expression) do { \
    if (!(expression)) { \
        fprintf(stderr, "test_btree_overflow:%d: assertion failed: %s\n", __LINE__, #expression); \
        return EXIT_FAILURE; \
    } \
} while (0)

static void write_u64_be(uint8_t *buffer, uint64_t value) {
    for (size_t index = 0; index < 8; index++) {
        buffer[index] = (uint8_t)(value >> (56U - (unsigned int)(index * 8U)));
    }
}

static void write_u16_be(uint8_t *buffer, uint16_t value) {
    buffer[0] = (uint8_t)(value >> 8);
    buffer[1] = (uint8_t)value;
}

static int verify_lengths(const char *database_path, btree_t *tree) {
    static const uint32_t lengths[] = {
        0, 16, 256, 257, BTF_OVERFLOW_PAYLOAD_MAX,
        BTF_OVERFLOW_PAYLOAD_MAX + 1U, 4096
    };
    uint8_t expected[4096];
    uint8_t actual[4096];
    for (uint32_t index = 0; index < sizeof(expected); index++) {
        expected[index] = (uint8_t)((index * 53U) ^ (index >> 3));
    }

    (void)database_path;
    for (uint32_t index = 0; index < sizeof(lengths) / sizeof(lengths[0]); index++) {
        uint8_t key[4] = {(uint8_t)(index >> 24), (uint8_t)(index >> 16),
                          (uint8_t)(index >> 8), (uint8_t)index};
        uint32_t length = lengths[index];
        CHECK(btree_insert(tree, index + 100U, key, sizeof(key),
                           expected, length) == 0);
        uint32_t actual_len = 0;
        CHECK(btree_get(tree, index + 100U, key, sizeof(key), actual,
                        &actual_len) == BTREE_FOUND);
        CHECK(actual_len == length);
        CHECK(memcmp(actual, expected, length) == 0);
    }

    static const uint32_t update_lengths[] = {257, 16, 4096, 256, 4057, 0};
    const uint8_t update_key[] = "toggle-storage";
    for (uint32_t index = 0; index < sizeof(update_lengths) / sizeof(update_lengths[0]); index++) {
        uint32_t length = update_lengths[index];
        CHECK(btree_insert(tree, 900U, update_key, sizeof(update_key) - 1,
                           expected, length) == 0);
        uint32_t actual_len = 0;
        CHECK(btree_get(tree, 900U, update_key, sizeof(update_key) - 1,
                        actual, &actual_len) == BTREE_FOUND);
        CHECK(actual_len == length);
        CHECK(memcmp(actual, expected, length) == 0);
    }
    CHECK(btree_check(tree));
    return EXIT_SUCCESS;
}

static int corrupt_chain_case(const char *directory, const char *name,
                              uint32_t value_len, unsigned int corruption) {
    char path[256];
    int path_len = snprintf(path, sizeof(path), "%s/%s.db", directory, name);
    CHECK(path_len > 0 && (size_t)path_len < sizeof(path));
    pager_t *pager = pager_open(path);
    CHECK(pager != NULL);
    btree_t *tree = btree_open(pager);
    CHECK(tree != NULL);

    uint8_t value[4096];
    memset(value, 0x6B, sizeof(value));
    static const uint8_t key[] = "corruption-key";
    CHECK(btree_insert(tree, 77, key, sizeof(key) - 1, value, value_len) == 0);

    uint8_t page[PAGE_SIZE];
    CHECK(pager_read_page(pager, 2, page) == 0);
    if (corruption == 0) {
        page[4] = BTF_PAGE_LEAF;
    } else if (corruption == 1) {
        write_u16_be(page + 32, 1);
    } else if (corruption == 2) {
        CHECK(pager->total_pages == 3);
        uint8_t extra[PAGE_SIZE];
        CHECK(btf_overflow_page_encode(extra, 0, value, 1, 0) == 0);
        CHECK(pager_write_page(pager, 3, extra) == 0);
        write_u64_be(page + 24, 3);
    } else if (corruption == 3) {
        CHECK(value_len == 4096 && pager->total_pages == 4);
        write_u64_be(page + 24, 3);
        uint8_t second[PAGE_SIZE];
        CHECK(pager_read_page(pager, 3, second) == 0);
        write_u64_be(second + 24, 2);
        CHECK(pager_write_page(pager, 3, second) == 0);
    } else if (corruption == 4) {
        write_u64_be(page + 24, 0);
    }
    CHECK(pager_write_page(pager, 2, page) == 0);
    CHECK(pager_sync(pager) == 0);

    uint8_t output[4096];
    uint32_t output_len = 0;
    CHECK(btree_get(tree, 77, key, sizeof(key) - 1,
                    output, &output_len) == BTREE_ERROR);
    CHECK(!btree_check(tree));

    free(tree);
    CHECK(pager_close(pager) == 0);
    CHECK(unlink(path) == 0);
    return EXIT_SUCCESS;
}

static int shared_chain_case(const char *directory) {
    char path[256];
    int path_len = snprintf(path, sizeof(path), "%s/shared-chain.db", directory);
    CHECK(path_len > 0 && (size_t)path_len < sizeof(path));
    pager_t *pager = pager_open(path);
    CHECK(pager != NULL);
    btree_t *tree = btree_open(pager);
    CHECK(tree != NULL);

    uint8_t value[257];
    memset(value, 0xC4, sizeof(value));
    static const uint8_t key_a[] = "shared-a";
    static const uint8_t key_b[] = "shared-b";
    CHECK(btree_insert(tree, 10, key_a, sizeof(key_a) - 1, value, sizeof(value)) == 0);
    CHECK(btree_insert(tree, 20, key_b, sizeof(key_b) - 1, value, sizeof(value)) == 0);

    uint8_t leaf_page[PAGE_SIZE];
    CHECK(pager_read_page(pager, tree->root_page_id, leaf_page) == 0);
    btf_node_page_t node;
    CHECK(btf_node_page_decode(leaf_page, pager->total_pages, &node) == 0);
    CHECK(node.type == BTF_PAGE_LEAF && node.cell_count == 2);
    const uint8_t *first_cell = NULL;
    const uint8_t *second_cell = NULL;
    uint16_t first_len = 0;
    uint16_t second_len = 0;
    CHECK(btf_node_page_get_cell(&node, 0, &first_cell, &first_len) == 0);
    CHECK(btf_node_page_get_cell(&node, 1, &second_cell, &second_len) == 0);
    uint64_t shared_page_id = 0;
    for (size_t index = 0; index < 8; index++) {
        shared_page_id = (shared_page_id << 8) | first_cell[15 + index];
    }
    uint8_t *mutable_second_cell = (uint8_t *)second_cell;
    write_u64_be(mutable_second_cell + 15, shared_page_id);
    CHECK(pager_write_page(pager, tree->root_page_id, leaf_page) == 0);
    CHECK(pager_sync(pager) == 0);
    CHECK(!btree_check(tree));

    free(tree);
    CHECK(pager_close(pager) == 0);
    CHECK(unlink(path) == 0);
    return EXIT_SUCCESS;
}

int main(void) {
    char directory[] = "/tmp/wpse-btree-overflow-XXXXXX";
    CHECK(mkdtemp(directory) != NULL);
    char path[256];
    int path_len = snprintf(path, sizeof(path), "%s/values.db", directory);
    CHECK(path_len > 0 && (size_t)path_len < sizeof(path));

    pager_t *pager = pager_open(path);
    CHECK(pager != NULL);
    btree_t *tree = btree_open(pager);
    CHECK(tree != NULL);
    CHECK(verify_lengths(path, tree) == EXIT_SUCCESS);
    free(tree);
    CHECK(pager_close(pager) == 0);

    pager = pager_open(path);
    CHECK(pager != NULL);
    tree = btree_open(pager);
    CHECK(tree != NULL && btree_check(tree));
    CHECK(verify_lengths(path, tree) == EXIT_SUCCESS);
    free(tree);
    CHECK(pager_close(pager) == 0);
    CHECK(unlink(path) == 0);

    CHECK(corrupt_chain_case(directory, "wrong-type", 257, 0) == EXIT_SUCCESS);
    CHECK(corrupt_chain_case(directory, "short-payload", 257, 1) == EXIT_SUCCESS);
    CHECK(corrupt_chain_case(directory, "long-chain", 257, 2) == EXIT_SUCCESS);
    CHECK(corrupt_chain_case(directory, "cycle", 4096, 3) == EXIT_SUCCESS);
    CHECK(corrupt_chain_case(directory, "short-chain", 4096, 4) == EXIT_SUCCESS);
    CHECK(shared_chain_case(directory) == EXIT_SUCCESS);
    CHECK(rmdir(directory) == 0);
    puts("B-tree overflow tests passed");
    return EXIT_SUCCESS;
}
