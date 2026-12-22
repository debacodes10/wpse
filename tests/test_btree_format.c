#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "btree_format.h"

#define CHECK(expression) do { \
    if (!(expression)) { \
        fprintf(stderr, "test_btree_format:%d: assertion failed: %s\n", __LINE__, #expression); \
        return EXIT_FAILURE; \
    } \
} while (0)

int main(void) {
    uint8_t page[BTF_PAGE_SIZE];
    uint64_t lsn = 0;
    btf_metadata_t metadata = {.root_page_id = 1, .free_list_head = 7};
    CHECK(btf_metadata_encode(page, &metadata, UINT64_C(0x0102030405060708)) == 0);
    CHECK(page[0] == 'W' && page[1] == 'P' && page[2] == 'G' && page[3] == 'E');
    CHECK(page[4] == BTF_PAGE_METADATA && page[5] == BTF_FORMAT_VERSION);
    CHECK(page[8] == 0 && page[9] == 0 && page[10] == 0 && page[11] == 0);
    CHECK(page[16] == 1 && page[23] == 8);

    btf_metadata_t decoded_metadata;
    CHECK(btf_metadata_decode(page, 8, &decoded_metadata, &lsn) == 0);
    CHECK(decoded_metadata.root_page_id == 1 && decoded_metadata.free_list_head == 7);
    CHECK(lsn == UINT64_C(0x0102030405060708));
    CHECK(!btf_page_id_valid(0, 8));
    CHECK(!btf_page_id_valid(8, 8));
    CHECK(btf_page_id_valid(7, 8));

    uint8_t incompatible[BTF_PAGE_SIZE];
    memcpy(incompatible, page, sizeof(incompatible));
    incompatible[5] = (uint8_t)(BTF_FORMAT_VERSION + 1U);
    CHECK(btf_metadata_decode(incompatible, 8, &decoded_metadata, NULL) < 0);
    memcpy(incompatible, page, sizeof(incompatible));
    incompatible[35] = (uint8_t)(BTF_FORMAT_VERSION + 1U);
    CHECK(btf_metadata_decode(incompatible, 8, &decoded_metadata, NULL) < 0);
    CHECK(btf_metadata_decode(page, 1, &decoded_metadata, NULL) < 0);

    uint8_t node_page[BTF_PAGE_SIZE];
    CHECK(btf_node_page_init(node_page, BTF_PAGE_LEAF, 4, 99) == 0);
    static const uint8_t cell_a[] = {0x01, 0x02, 0x03};
    static const uint8_t cell_b[] = {0x04, 0x05};
    btf_node_page_t decoded_node;
    CHECK(btf_node_page_decode(node_page, 8, &decoded_node) == 0);
    CHECK(btf_node_page_insert_at(&decoded_node, 0, cell_a, sizeof(cell_a)) == 0);
    CHECK(btf_node_page_insert_at(&decoded_node, 1, cell_b, sizeof(cell_b)) == 0);
    static const uint8_t cell_middle[] = {0x06, 0x07, 0x08, 0x09};
    CHECK(btf_node_page_insert_at(&decoded_node, 1, cell_middle, sizeof(cell_middle)) == 0);
    CHECK(decoded_node.type == BTF_PAGE_LEAF && decoded_node.link == 4);
    CHECK(decoded_node.cell_count == 3 && decoded_node.lsn == 99);
    const uint8_t *cell_out = NULL;
    uint16_t cell_len = 0;
    CHECK(btf_node_page_get_cell(&decoded_node, 0, &cell_out, &cell_len) == 0);
    CHECK(cell_len == sizeof(cell_a) && memcmp(cell_out, cell_a, cell_len) == 0);
    CHECK(btf_node_page_get_cell(&decoded_node, 1, &cell_out, &cell_len) == 0);
    CHECK(cell_len == sizeof(cell_middle) && memcmp(cell_out, cell_middle, cell_len) == 0);
    CHECK(btf_node_page_get_cell(&decoded_node, 2, &cell_out, &cell_len) == 0);
    CHECK(cell_len == sizeof(cell_b) && memcmp(cell_out, cell_b, cell_len) == 0);
    CHECK(btf_node_page_get_cell(&decoded_node, 3, &cell_out, &cell_len) < 0);

    uint8_t replacement[240];
    memset(replacement, 0x5C, sizeof(replacement));
    CHECK(btf_node_page_replace(&decoded_node, 1, replacement, sizeof(replacement)) == 0);
    uint16_t fragmented_free_start = decoded_node.free_start;
    CHECK(btf_node_page_replace(&decoded_node, 1, cell_middle, sizeof(cell_middle)) == 0);
    CHECK(btf_node_page_compact(&decoded_node) == 0);
    CHECK(decoded_node.free_start > fragmented_free_start);
    CHECK(btf_node_page_get_cell(&decoded_node, 1, &cell_out, &cell_len) == 0);
    CHECK(cell_len == sizeof(cell_middle) && memcmp(cell_out, cell_middle, cell_len) == 0);

    uint8_t oversized_cell[BTF_PAGE_SIZE];
    memset(oversized_cell, 0xA7, sizeof(oversized_cell));
    uint8_t before_failed_insert[BTF_PAGE_SIZE];
    memcpy(before_failed_insert, node_page, sizeof(node_page));
    CHECK(btf_node_page_insert_at(&decoded_node, 1, oversized_cell,
                                  sizeof(oversized_cell)) < 0);
    CHECK(memcmp(before_failed_insert, node_page, sizeof(node_page)) == 0);

    CHECK(btf_node_page_decode(node_page, 8, &decoded_node) == 0);
    node_page[BTF_NODE_HEADER_SIZE] = 0;
    node_page[BTF_NODE_HEADER_SIZE + 1] = 0;
    CHECK(btf_node_page_decode(node_page, 8, &decoded_node) < 0);

    uint8_t key[BTF_MAX_KEY];
    uint8_t inline_value[BTF_INLINE_VALUE_MAX];
    memset(key, 'k', sizeof(key));
    for (size_t index = 0; index < sizeof(inline_value); index++) {
        inline_value[index] = (uint8_t)index;
    }

    uint8_t encoded_cell[BTF_PAGE_SIZE];
    size_t encoded_len = 0;
    btf_leaf_cell_t leaf = {
        .hash = UINT64_C(0x0102030405060708),
        .key_len = BTF_MAX_KEY,
        .key = key,
        .value_len = BTF_INLINE_VALUE_MAX,
        .value_storage = BTF_VALUE_INLINE,
        .overflow_page_id = 0,
        .inline_value = inline_value
    };
    CHECK(btf_leaf_cell_encode(encoded_cell, sizeof(encoded_cell), &leaf, &encoded_len) == 0);
    CHECK(encoded_len == BTF_LEAF_CELL_HEADER_SIZE + BTF_MAX_KEY + BTF_INLINE_VALUE_MAX);
    CHECK(encoded_cell[0] == 1 && encoded_cell[7] == 8);
    btf_leaf_cell_t decoded_leaf;
    CHECK(btf_leaf_cell_decode(encoded_cell, encoded_len, 8, &decoded_leaf) == 0);
    CHECK(decoded_leaf.hash == leaf.hash && decoded_leaf.key_len == BTF_MAX_KEY);
    CHECK(decoded_leaf.value_len == BTF_INLINE_VALUE_MAX);
    CHECK(memcmp(decoded_leaf.key, key, sizeof(key)) == 0);
    CHECK(memcmp(decoded_leaf.inline_value, inline_value, sizeof(inline_value)) == 0);

    leaf.value_len = BTF_INLINE_VALUE_MAX + 1U;
    leaf.value_storage = BTF_VALUE_OVERFLOW;
    leaf.overflow_page_id = 3;
    leaf.inline_value = NULL;
    CHECK(btf_leaf_cell_encode(encoded_cell, sizeof(encoded_cell), &leaf, &encoded_len) == 0);
    CHECK(btf_leaf_cell_decode(encoded_cell, encoded_len, 8, &decoded_leaf) == 0);
    CHECK(btf_leaf_cell_decode(encoded_cell, encoded_len, 3, &decoded_leaf) < 0);
    CHECK(decoded_leaf.value_storage == BTF_VALUE_OVERFLOW);
    CHECK(decoded_leaf.value_len == BTF_INLINE_VALUE_MAX + 1U);
    CHECK(decoded_leaf.overflow_page_id == 3 && decoded_leaf.inline_value == NULL);

    btf_internal_cell_t internal = {
        .hash = 17,
        .key_len = BTF_MAX_KEY,
        .key = key,
        .right_child_page_id = 8
    };
    CHECK(btf_internal_cell_encode(encoded_cell, sizeof(encoded_cell), &internal, &encoded_len) == 0);
    btf_internal_cell_t decoded_internal;
    CHECK(btf_internal_cell_decode(encoded_cell, encoded_len, 9, &decoded_internal) == 0);
    CHECK(btf_internal_cell_decode(encoded_cell, encoded_len, 8, &decoded_internal) < 0);
    CHECK(decoded_internal.hash == internal.hash && decoded_internal.key_len == BTF_MAX_KEY);
    CHECK(decoded_internal.right_child_page_id == 8);

    static const uint8_t lower[] = "a";
    static const uint8_t separator[] = "b";
    static const uint8_t upper[] = "c";
    CHECK(!btf_separator_goes_right(5, lower, 1, 5, separator, 1));
    CHECK(btf_separator_goes_right(5, separator, 1, 5, separator, 1));
    CHECK(btf_separator_goes_right(5, upper, 1, 5, separator, 1));
    CHECK(btf_separator_goes_right(6, lower, 1, 5, separator, 1));
    CHECK(btf_compare_keys(5, lower, 1, 5, upper, 1) < 0);

    uint8_t overflow_payload[BTF_OVERFLOW_PAYLOAD_MAX];
    memset(overflow_payload, 0xA5, sizeof(overflow_payload));
    CHECK(btf_overflow_page_encode(page, 7, overflow_payload,
                                   sizeof(overflow_payload), 123) == 0);
    btf_overflow_page_t decoded_overflow;
    CHECK(btf_overflow_page_decode(page, 8, &decoded_overflow, &lsn) == 0);
    CHECK(decoded_overflow.next_page_id == 7);
    CHECK(decoded_overflow.payload_len == sizeof(overflow_payload));
    CHECK(decoded_overflow.payload[0] == 0xA5 && decoded_overflow.payload[sizeof(overflow_payload) - 1] == 0xA5);
    CHECK(lsn == 123);
    CHECK(btf_overflow_page_decode(page, 7, &decoded_overflow, NULL) < 0);

    puts("B-tree page format tests passed");
    return EXIT_SUCCESS;
}
