#include "btree.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "btree_format.h"
#include "protocol.h"

static void report_incompatible_file(void) {
    fprintf(stderr, "B-tree: refusing legacy, corrupt, or unsupported database format\n");
    errno = EINVAL;
}

static int read_leaf_page(btree_t *tree, uint8_t page[BTF_PAGE_SIZE],
                          btf_node_page_t *node) {
    if (tree == NULL || tree->pager == NULL ||
        pager_read_page(tree->pager, tree->root_page_id, page) < 0 ||
        btf_node_page_decode(page, tree->pager->total_pages, node) < 0 ||
        node->type != BTF_PAGE_LEAF) {
        return -1;
    }
    return 0;
}

static int find_leaf_slot(const btf_node_page_t *node, uint64_t hash,
                          const uint8_t *key, uint16_t key_len,
                          uint64_t page_count,
                          uint16_t *slot_out, bool *found_out) {
    uint16_t low = 0;
    uint16_t high = node->cell_count;

    while (low < high) {
        uint16_t middle = (uint16_t)(low + (high - low) / 2U);
        const uint8_t *encoded_cell = NULL;
        uint16_t encoded_len = 0;
        btf_leaf_cell_t cell;
        if (btf_node_page_get_cell(node, middle, &encoded_cell, &encoded_len) < 0 ||
            btf_leaf_cell_decode(encoded_cell, encoded_len, page_count, &cell) < 0) {
            return -1;
        }
        int comparison = btf_compare_keys(hash, key, key_len,
                                           cell.hash, cell.key, cell.key_len);
        if (comparison > 0) low = (uint16_t)(middle + 1U);
        else high = middle;
    }

    *slot_out = low;
    *found_out = false;
    if (low < node->cell_count) {
        const uint8_t *encoded_cell = NULL;
        uint16_t encoded_len = 0;
        btf_leaf_cell_t cell;
        if (btf_node_page_get_cell(node, low, &encoded_cell, &encoded_len) < 0 ||
            btf_leaf_cell_decode(encoded_cell, encoded_len, page_count, &cell) < 0) {
            return -1;
        }
        *found_out = btf_compare_keys(hash, key, key_len,
                                      cell.hash, cell.key, cell.key_len) == 0;
    }
    return 0;
}

static int decode_leaf_cell(const btree_t *tree, const btf_node_page_t *node,
                            uint16_t slot, btf_leaf_cell_t *cell) {
    const uint8_t *encoded_cell = NULL;
    uint16_t encoded_len = 0;
    if (btf_node_page_get_cell(node, slot, &encoded_cell, &encoded_len) < 0 ||
        btf_leaf_cell_decode(encoded_cell, encoded_len, tree->pager->total_pages, cell) < 0 ||
        cell->value_storage != BTF_VALUE_INLINE || cell->value_len > MAX_VAL) {
        return -1;
    }
    return 0;
}

btree_t *btree_open(pager_t *pager) {
    if (pager == NULL) {
        errno = EINVAL;
        return NULL;
    }

    btree_t *tree = malloc(sizeof(*tree));
    if (tree == NULL) return NULL;
    tree->pager = pager;

    if (pager->total_pages == 0) {
        tree->root_page_id = 1;
        uint8_t root_page[BTF_PAGE_SIZE];
        uint8_t metadata_page[BTF_PAGE_SIZE];
        btf_metadata_t metadata = {.root_page_id = tree->root_page_id, .free_list_head = 0};
        if (btf_node_page_init(root_page, BTF_PAGE_LEAF, 0, 0) < 0 ||
            btf_metadata_encode(metadata_page, &metadata, 0) < 0 ||
            pager_write_page(pager, tree->root_page_id, root_page) < 0 ||
            pager_write_page(pager, 0, metadata_page) < 0 || pager_sync(pager) < 0) {
            free(tree);
            return NULL;
        }
        return tree;
    }

    uint8_t metadata_page[BTF_PAGE_SIZE];
    btf_metadata_t metadata;
    if (pager->total_pages < 2 || pager_read_page(pager, 0, metadata_page) < 0 ||
        btf_metadata_decode(metadata_page, pager->total_pages, &metadata, NULL) < 0) {
        report_incompatible_file();
        free(tree);
        return NULL;
    }

    tree->root_page_id = metadata.root_page_id;
    uint8_t root_page[BTF_PAGE_SIZE];
    btf_node_page_t root_node;
    if (read_leaf_page(tree, root_page, &root_node) < 0) {
        report_incompatible_file();
        free(tree);
        return NULL;
    }

    for (uint16_t index = 0; index < root_node.cell_count; index++) {
        btf_leaf_cell_t cell;
        if (decode_leaf_cell(tree, &root_node, index, &cell) < 0 ||
            cell.value_storage != BTF_VALUE_INLINE) {
            report_incompatible_file();
            free(tree);
            return NULL;
        }
        if (index > 0) {
            btf_leaf_cell_t previous;
            if (decode_leaf_cell(tree, &root_node, (uint16_t)(index - 1U), &previous) < 0 ||
                btf_compare_keys(previous.hash, previous.key, previous.key_len,
                                 cell.hash, cell.key, cell.key_len) >= 0) {
                report_incompatible_file();
                free(tree);
                return NULL;
            }
        }
    }
    return tree;
}

int btree_insert(btree_t *tree, uint64_t hash, const uint8_t *key,
                 uint16_t key_len, const uint8_t *value, uint32_t val_len) {
    if (tree == NULL || key == NULL || key_len == 0 || key_len > BTF_MAX_KEY ||
        val_len > MAX_VAL || (val_len > 0 && value == NULL)) {
        errno = EINVAL;
        return -1;
    }

    uint8_t page[BTF_PAGE_SIZE];
    btf_node_page_t node;
    if (read_leaf_page(tree, page, &node) < 0) return -1;

    uint16_t slot = 0;
    bool found = false;
    if (find_leaf_slot(&node, hash, key, key_len, tree->pager->total_pages,
                       &slot, &found) < 0) return -1;

    uint8_t encoded_cell[BTF_LEAF_CELL_HEADER_SIZE + BTF_MAX_KEY + MAX_VAL];
    size_t encoded_len = 0;
    btf_leaf_cell_t cell = {
        .hash = hash,
        .key_len = key_len,
        .key = key,
        .value_len = val_len,
        .value_storage = BTF_VALUE_INLINE,
        .overflow_page_id = 0,
        .inline_value = value
    };
    if (btf_leaf_cell_encode(encoded_cell, sizeof(encoded_cell), &cell, &encoded_len) < 0 ||
        encoded_len > UINT16_MAX) {
        errno = EINVAL;
        return -1;
    }

    int mutation_result;
    if (found) {
        mutation_result = btf_node_page_replace(&node, slot, encoded_cell,
                                                (uint16_t)encoded_len);
    } else {
        mutation_result = btf_node_page_insert_at(&node, slot, encoded_cell,
                                                  (uint16_t)encoded_len);
    }
    if (mutation_result < 0) {
        errno = ENOSPC;
        return -1;
    }

    if (pager_write_page(tree->pager, tree->root_page_id, page) < 0 ||
        pager_sync(tree->pager) < 0) {
        return -1;
    }
    return 0;
}

bool btree_get(btree_t *tree, uint64_t hash, const uint8_t *key,
               uint16_t key_len, uint8_t *val_out, uint32_t *len_out) {
    if (tree == NULL || key == NULL || key_len == 0 || key_len > BTF_MAX_KEY ||
        val_out == NULL || len_out == NULL) {
        return false;
    }

    uint8_t page[BTF_PAGE_SIZE];
    btf_node_page_t node;
    if (read_leaf_page(tree, page, &node) < 0) return false;

    uint16_t slot = 0;
    bool found = false;
    if (find_leaf_slot(&node, hash, key, key_len, tree->pager->total_pages,
                       &slot, &found) < 0 || !found) {
        return false;
    }

    btf_leaf_cell_t cell;
    if (decode_leaf_cell(tree, &node, slot, &cell) < 0) return false;
    *len_out = cell.value_len;
    if (cell.value_len > 0) memcpy(val_out, cell.inline_value, cell.value_len);
    return true;
}

bool btree_check(btree_t *tree) {
    if (tree == NULL) return false;
    uint8_t page[BTF_PAGE_SIZE];
    btf_node_page_t node;
    if (read_leaf_page(tree, page, &node) < 0) return false;

    btf_leaf_cell_t previous;
    for (uint16_t index = 0; index < node.cell_count; index++) {
        btf_leaf_cell_t current;
        if (decode_leaf_cell(tree, &node, index, &current) < 0 ||
            current.value_storage != BTF_VALUE_INLINE) {
            return false;
        }
        if (index > 0 && btf_compare_keys(previous.hash, previous.key, previous.key_len,
                                           current.hash, current.key, current.key_len) >= 0) {
            return false;
        }
        previous = current;
    }
    return true;
}
