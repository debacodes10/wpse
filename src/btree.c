#include "btree.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "btree_format.h"
#include "protocol.h"

#define BTREE_MAX_DEPTH 64U
#define BTREE_MAX_CELLS (((BTF_PAGE_SIZE - BTF_NODE_HEADER_SIZE) / BTF_NODE_SLOT_SIZE) + 1U)
#define BTREE_CELL_BLOB_CAP (2U * BTF_PAGE_SIZE)
#define BTREE_MAX_STAGED_PAGES (2U * BTREE_MAX_DEPTH + BTREE_MAX_OVERFLOW_PAGES + 3U)
#define BTREE_MAX_OVERFLOW_PAGES ((MAX_VAL + BTF_OVERFLOW_PAYLOAD_MAX - 1U) / BTF_OVERFLOW_PAYLOAD_MAX)

typedef struct {
    uint64_t page_id;
    uint16_t child_index;
} path_entry_t;

typedef struct {
    uint16_t offset;
    uint16_t length;
} cell_ref_t;

typedef struct {
    uint64_t page_id;
    uint8_t bytes[BTF_PAGE_SIZE];
} staged_page_t;

typedef struct {
    staged_page_t *pages;
    size_t page_count;
    uint64_t next_page_id;
    uint64_t new_root_page_id;
    bool root_changed;
    btree_t *tree;
} write_txn_t;

typedef struct {
    bool valid;
    uint64_t hash;
    uint16_t key_len;
    uint8_t key[BTF_MAX_KEY];
} key_bound_t;

typedef struct {
    uint8_t *visited;
    uint64_t page_count;
    int leaf_depth;
    bool has_previous_leaf;
    uint64_t previous_leaf_page_id;
    uint64_t previous_leaf_next_id;
    key_bound_t previous_leaf_max;
} check_context_t;

static int validate_overflow_chain(btree_t *tree, const btf_leaf_cell_t *cell,
                                   uint8_t *visited_pages, uint8_t *value_out);
static int txn_allocate_page(write_txn_t *transaction, uint64_t *page_id_out);
static int txn_stage_page(write_txn_t *transaction, uint64_t page_id,
                          const uint8_t page[BTF_PAGE_SIZE]);

static void report_incompatible_file(void) {
    fprintf(stderr, "B-tree: refusing legacy, corrupt, or unsupported database format\n");
    errno = EINVAL;
}

static int read_node_page(btree_t *tree, uint64_t page_id,
                          uint8_t page[BTF_PAGE_SIZE], btf_node_page_t *node) {
    if (tree == NULL || tree->pager == NULL ||
        !btf_page_id_valid(page_id, tree->pager->total_pages) ||
        pager_read_page(tree->pager, page_id, page) < 0 ||
        btf_node_page_decode(page, tree->pager->total_pages, node) < 0) {
        return -1;
    }
    return 0;
}

static int decode_leaf_cell(const btree_t *tree, const btf_node_page_t *node,
                            uint16_t slot, btf_leaf_cell_t *cell) {
    const uint8_t *encoded_cell = NULL;
    uint16_t encoded_len = 0;
    if (btf_node_page_get_cell(node, slot, &encoded_cell, &encoded_len) < 0 ||
        btf_leaf_cell_decode(encoded_cell, encoded_len, tree->pager->total_pages, cell) < 0 ||
        cell->value_len > MAX_VAL ||
        (cell->value_storage != BTF_VALUE_INLINE &&
         cell->value_storage != BTF_VALUE_OVERFLOW)) {
        return -1;
    }
    return 0;
}

static int validate_overflow_chain(btree_t *tree, const btf_leaf_cell_t *cell,
                                   uint8_t *visited_pages, uint8_t *value_out) {
    if (tree == NULL || cell == NULL || cell->value_len > MAX_VAL) return -1;
    if (cell->value_storage == BTF_VALUE_INLINE) {
        if (cell->value_len > BTF_INLINE_VALUE_MAX || cell->overflow_page_id != 0) return -1;
        if (value_out != NULL && cell->value_len > 0) {
            memcpy(value_out, cell->inline_value, cell->value_len);
        }
        return 0;
    }
    if (cell->value_storage != BTF_VALUE_OVERFLOW ||
        cell->value_len <= BTF_INLINE_VALUE_MAX || cell->overflow_page_id == 0) {
        return -1;
    }

    uint32_t expected_page_count = (cell->value_len + BTF_OVERFLOW_PAYLOAD_MAX - 1U) /
                                   BTF_OVERFLOW_PAYLOAD_MAX;
    if (expected_page_count == 0 || expected_page_count > BTREE_MAX_OVERFLOW_PAGES) return -1;
    uint64_t chain_pages[BTREE_MAX_OVERFLOW_PAGES];
    uint64_t page_id = cell->overflow_page_id;
    uint32_t bytes_copied = 0;

    for (uint32_t index = 0; index < expected_page_count; index++) {
        if (!btf_page_id_valid(page_id, tree->pager->total_pages)) return -1;
        for (uint32_t prior = 0; prior < index; prior++) {
            if (chain_pages[prior] == page_id) return -1;
        }
        if (visited_pages != NULL && visited_pages[page_id] != 0) return -1;
        chain_pages[index] = page_id;

        uint8_t page[BTF_PAGE_SIZE];
        btf_overflow_page_t overflow;
        if (pager_read_page(tree->pager, page_id, page) < 0 ||
            btf_overflow_page_decode(page, tree->pager->total_pages,
                                     &overflow, NULL) < 0) {
            return -1;
        }
        uint32_t remaining = cell->value_len - bytes_copied;
        uint16_t expected_chunk = (uint16_t)(remaining > BTF_OVERFLOW_PAYLOAD_MAX ?
                                             BTF_OVERFLOW_PAYLOAD_MAX : remaining);
        if (overflow.payload_len != expected_chunk ||
            (index + 1U < expected_page_count && overflow.next_page_id == 0) ||
            (index + 1U == expected_page_count && overflow.next_page_id != 0)) {
            return -1;
        }
        if (value_out != NULL) {
            memcpy(value_out + bytes_copied, overflow.payload, overflow.payload_len);
        }
        bytes_copied += overflow.payload_len;
        page_id = overflow.next_page_id;
    }
    if (bytes_copied != cell->value_len || page_id != 0) return -1;
    if (visited_pages != NULL) {
        for (uint32_t index = 0; index < expected_page_count; index++) {
            visited_pages[chain_pages[index]] = 1;
        }
    }
    return 0;
}

static int stage_overflow_chain(write_txn_t *transaction, const uint8_t *value,
                                uint32_t value_len, uint64_t *first_page_id_out) {
    if (transaction == NULL || value == NULL || value_len <= BTF_INLINE_VALUE_MAX ||
        value_len > MAX_VAL || first_page_id_out == NULL) {
        return -1;
    }

    uint32_t page_count = (value_len + BTF_OVERFLOW_PAYLOAD_MAX - 1U) /
                          BTF_OVERFLOW_PAYLOAD_MAX;
    if (page_count == 0 || page_count > BTREE_MAX_OVERFLOW_PAGES) return -1;
    uint64_t page_ids[BTREE_MAX_OVERFLOW_PAGES];
    for (uint32_t index = 0; index < page_count; index++) {
        if (txn_allocate_page(transaction, &page_ids[index]) < 0) return -1;
    }

    uint32_t offset = 0;
    for (uint32_t index = 0; index < page_count; index++) {
        uint32_t remaining = value_len - offset;
        uint16_t chunk_len = (uint16_t)(remaining > BTF_OVERFLOW_PAYLOAD_MAX ?
                                        BTF_OVERFLOW_PAYLOAD_MAX : remaining);
        uint64_t next_page_id = index + 1U < page_count ? page_ids[index + 1U] : 0;
        uint8_t page[BTF_PAGE_SIZE];
        if (btf_overflow_page_encode(page, next_page_id, value + offset,
                                     chunk_len, 0) < 0 ||
            txn_stage_page(transaction, page_ids[index], page) < 0) {
            return -1;
        }
        offset += chunk_len;
    }
    if (offset != value_len) return -1;
    *first_page_id_out = page_ids[0];
    return 0;
}

static int decode_internal_cell(const btree_t *tree, const btf_node_page_t *node,
                                uint16_t slot, btf_internal_cell_t *cell) {
    const uint8_t *encoded_cell = NULL;
    uint16_t encoded_len = 0;
    if (btf_node_page_get_cell(node, slot, &encoded_cell, &encoded_len) < 0 ||
        btf_internal_cell_decode(encoded_cell, encoded_len,
                                 tree->pager->total_pages, cell) < 0) {
        return -1;
    }
    return 0;
}

static int find_leaf_slot(const btree_t *tree, const btf_node_page_t *node,
                          uint64_t hash, const uint8_t *key, uint16_t key_len,
                          uint16_t *slot_out, bool *found_out) {
    uint16_t low = 0;
    uint16_t high = node->cell_count;
    while (low < high) {
        uint16_t middle = (uint16_t)(low + (high - low) / 2U);
        btf_leaf_cell_t cell;
        if (decode_leaf_cell(tree, node, middle, &cell) < 0) return -1;
        int comparison = btf_compare_keys(hash, key, key_len,
                                           cell.hash, cell.key, cell.key_len);
        if (comparison > 0) low = (uint16_t)(middle + 1U);
        else high = middle;
    }

    *slot_out = low;
    *found_out = false;
    if (low < node->cell_count) {
        btf_leaf_cell_t cell;
        if (decode_leaf_cell(tree, node, low, &cell) < 0) return -1;
        *found_out = btf_compare_keys(hash, key, key_len,
                                      cell.hash, cell.key, cell.key_len) == 0;
    }
    return 0;
}

static int validate_leaf_order(const btree_t *tree, const btf_node_page_t *node) {
    btf_leaf_cell_t previous;
    for (uint16_t index = 0; index < node->cell_count; index++) {
        btf_leaf_cell_t current;
        if (decode_leaf_cell(tree, node, index, &current) < 0) return -1;
        if (index > 0 && btf_compare_keys(previous.hash, previous.key, previous.key_len,
                                          current.hash, current.key, current.key_len) >= 0) {
            return -1;
        }
        previous = current;
    }
    return 0;
}

static int validate_internal_order(const btree_t *tree, const btf_node_page_t *node) {
    btf_internal_cell_t previous;
    for (uint16_t index = 0; index < node->cell_count; index++) {
        btf_internal_cell_t current;
        if (decode_internal_cell(tree, node, index, &current) < 0) return -1;
        if (index > 0 && btf_compare_keys(previous.hash, previous.key, previous.key_len,
                                          current.hash, current.key, current.key_len) >= 0) {
            return -1;
        }
        previous = current;
    }
    return 0;
}

static int find_internal_child(const btree_t *tree, const btf_node_page_t *node,
                               uint64_t hash, const uint8_t *key, uint16_t key_len,
                               uint16_t *child_index_out, uint64_t *child_page_id_out) {
    if (validate_internal_order(tree, node) < 0) return -1;

    uint16_t low = 0;
    uint16_t high = node->cell_count;
    while (low < high) {
        uint16_t middle = (uint16_t)(low + (high - low) / 2U);
        btf_internal_cell_t separator;
        if (decode_internal_cell(tree, node, middle, &separator) < 0) return -1;
        if (btf_separator_goes_right(hash, key, key_len,
                                     separator.hash, separator.key, separator.key_len)) {
            low = (uint16_t)(middle + 1U);
        } else {
            high = middle;
        }
    }

    *child_index_out = low;
    if (low == 0) {
        *child_page_id_out = node->link;
    } else {
        btf_internal_cell_t separator;
        if (decode_internal_cell(tree, node, (uint16_t)(low - 1U), &separator) < 0) return -1;
        *child_page_id_out = separator.right_child_page_id;
    }
    return btf_page_id_valid(*child_page_id_out, tree->pager->total_pages) ? 0 : -1;
}

static int descend_to_leaf(btree_t *tree, uint64_t hash,
                           const uint8_t *key, uint16_t key_len,
                           path_entry_t path[BTREE_MAX_DEPTH], size_t *path_depth_out,
                           uint8_t leaf_page[BTF_PAGE_SIZE], btf_node_page_t *leaf_node,
                           uint64_t *leaf_page_id_out) {
    uint64_t visited[BTREE_MAX_DEPTH];
    size_t visited_count = 0;
    size_t path_depth = 0;
    uint64_t page_id = tree->root_page_id;

    for (;;) {
        if (visited_count == BTREE_MAX_DEPTH ||
            !btf_page_id_valid(page_id, tree->pager->total_pages)) {
            return -1;
        }
        for (size_t index = 0; index < visited_count; index++) {
            if (visited[index] == page_id) return -1;
        }
        visited[visited_count++] = page_id;

        uint8_t page[BTF_PAGE_SIZE];
        btf_node_page_t node;
        if (read_node_page(tree, page_id, page, &node) < 0) return -1;
        if (node.type == BTF_PAGE_LEAF) {
            if (validate_leaf_order(tree, &node) < 0) return -1;
            memcpy(leaf_page, page, BTF_PAGE_SIZE);
            if (btf_node_page_decode(leaf_page, tree->pager->total_pages, leaf_node) < 0) return -1;
            *path_depth_out = path_depth;
            *leaf_page_id_out = page_id;
            return 0;
        }
        if (node.type != BTF_PAGE_INTERNAL || path_depth == BTREE_MAX_DEPTH) return -1;

        uint16_t child_index = 0;
        uint64_t child_page_id = 0;
        if (find_internal_child(tree, &node, hash, key, key_len,
                                &child_index, &child_page_id) < 0) {
            return -1;
        }
        path[path_depth].page_id = page_id;
        path[path_depth].child_index = child_index;
        path_depth++;
        page_id = child_page_id;
    }
}

static int txn_init(write_txn_t *transaction, btree_t *tree) {
    memset(transaction, 0, sizeof(*transaction));
    transaction->pages = calloc(BTREE_MAX_STAGED_PAGES, sizeof(*transaction->pages));
    if (transaction->pages == NULL) return -1;
    transaction->next_page_id = tree->pager->total_pages;
    transaction->tree = tree;
    return 0;
}

static void txn_dispose(write_txn_t *transaction) {
    free(transaction->pages);
    transaction->pages = NULL;
}

static int txn_allocate_page(write_txn_t *transaction, uint64_t *page_id_out) {
    uint64_t maximum_page_id = (uint64_t)INT64_MAX / BTF_PAGE_SIZE;
    if (transaction->next_page_id == UINT64_MAX ||
        transaction->next_page_id > maximum_page_id) {
        errno = EFBIG;
        return -1;
    }
    *page_id_out = transaction->next_page_id++;
    return 0;
}

static int txn_stage_page(write_txn_t *transaction, uint64_t page_id,
                          const uint8_t page[BTF_PAGE_SIZE]) {
    for (size_t index = 0; index < transaction->page_count; index++) {
        if (transaction->pages[index].page_id == page_id) {
            memcpy(transaction->pages[index].bytes, page, BTF_PAGE_SIZE);
            return 0;
        }
    }
    if (transaction->page_count >= BTREE_MAX_STAGED_PAGES) return -1;
    staged_page_t *staged = &transaction->pages[transaction->page_count++];
    staged->page_id = page_id;
    memcpy(staged->bytes, page, BTF_PAGE_SIZE);
    return 0;
}

static int txn_stage_metadata(write_txn_t *transaction, uint64_t root_page_id) {
    uint8_t metadata_page[BTF_PAGE_SIZE];
    btf_metadata_t metadata = {
        .root_page_id = root_page_id,
        .free_list_head = transaction->tree->free_list_head
    };
    if (btf_metadata_encode(metadata_page, &metadata, 0) < 0 ||
        txn_stage_page(transaction, 0, metadata_page) < 0) {
        return -1;
    }
    transaction->new_root_page_id = root_page_id;
    transaction->root_changed = true;
    return 0;
}

static int txn_flush(write_txn_t *transaction) {
    for (size_t index = 0; index < transaction->page_count; index++) {
        if (pager_write_page(transaction->tree->pager,
                             transaction->pages[index].page_id,
                             transaction->pages[index].bytes) < 0) {
            return -1;
        }
    }
    if (pager_sync(transaction->tree->pager) < 0) return -1;
    if (transaction->root_changed) {
        transaction->tree->root_page_id = transaction->new_root_page_id;
    }
    return 0;
}

static int node_init_and_decode(write_txn_t *transaction,
                                uint8_t page[BTF_PAGE_SIZE], btf_page_type_t type,
                                uint64_t link, uint64_t lsn,
                                btf_node_page_t *node) {
    return btf_node_page_init(page, type, link, lsn) < 0 ||
           btf_node_page_decode(page, transaction->next_page_id, node) < 0 ? -1 : 0;
}

static int node_append_range(btf_node_page_t *node, const uint8_t *blob,
                             const cell_ref_t *cells, size_t begin, size_t end) {
    for (size_t index = begin; index < end; index++) {
        if (btf_node_page_insert_at(node, node->cell_count,
                                    blob + cells[index].offset,
                                    cells[index].length) < 0) {
            return -1;
        }
    }
    return 0;
}

static int append_cell_to_blob(uint8_t blob[BTREE_CELL_BLOB_CAP], size_t *blob_used,
                               cell_ref_t cells[BTREE_MAX_CELLS], size_t *cell_count,
                               const uint8_t *cell, uint16_t cell_len) {
    if (cell == NULL || cell_len == 0 || *cell_count >= BTREE_MAX_CELLS ||
        *blob_used > BTREE_CELL_BLOB_CAP - cell_len) {
        return -1;
    }
    cells[*cell_count].offset = (uint16_t)*blob_used;
    cells[*cell_count].length = cell_len;
    memcpy(blob + *blob_used, cell, cell_len);
    (*blob_used) += cell_len;
    (*cell_count)++;
    return 0;
}

static int collect_leaf_cells(const btf_node_page_t *node, uint16_t slot,
                              bool found, const uint8_t *new_cell,
                              uint16_t new_cell_len,
                              uint8_t blob[BTREE_CELL_BLOB_CAP],
                              cell_ref_t cells[BTREE_MAX_CELLS], size_t *cell_count_out) {
    size_t blob_used = 0;
    size_t cell_count = 0;
    for (uint16_t old_index = 0; old_index < node->cell_count; old_index++) {
        if (old_index == slot) {
            if (append_cell_to_blob(blob, &blob_used, cells, &cell_count,
                                    new_cell, new_cell_len) < 0) return -1;
            if (found) continue;
        }
        const uint8_t *old_cell = NULL;
        uint16_t old_length = 0;
        if (btf_node_page_get_cell(node, old_index, &old_cell, &old_length) < 0 ||
            append_cell_to_blob(blob, &blob_used, cells, &cell_count,
                                old_cell, old_length) < 0) {
            return -1;
        }
    }
    if (slot == node->cell_count && !found &&
        append_cell_to_blob(blob, &blob_used, cells, &cell_count,
                            new_cell, new_cell_len) < 0) {
        return -1;
    }
    *cell_count_out = cell_count;
    return 0;
}

static int collect_internal_cells(const btf_node_page_t *node, uint16_t slot,
                                  const uint8_t *new_cell, uint16_t new_cell_len,
                                  uint8_t blob[BTREE_CELL_BLOB_CAP],
                                  cell_ref_t cells[BTREE_MAX_CELLS], size_t *cell_count_out) {
    size_t blob_used = 0;
    size_t cell_count = 0;
    for (uint16_t old_index = 0; old_index < node->cell_count; old_index++) {
        if (old_index == slot &&
            append_cell_to_blob(blob, &blob_used, cells, &cell_count,
                                new_cell, new_cell_len) < 0) {
            return -1;
        }
        const uint8_t *old_cell = NULL;
        uint16_t old_length = 0;
        if (btf_node_page_get_cell(node, old_index, &old_cell, &old_length) < 0 ||
            append_cell_to_blob(blob, &blob_used, cells, &cell_count,
                                old_cell, old_length) < 0) {
            return -1;
        }
    }
    if (slot == node->cell_count &&
        append_cell_to_blob(blob, &blob_used, cells, &cell_count,
                            new_cell, new_cell_len) < 0) {
        return -1;
    }
    *cell_count_out = cell_count;
    return 0;
}

static bool cells_fit_page(const cell_ref_t *cells, size_t begin, size_t end) {
    size_t used = BTF_NODE_HEADER_SIZE;
    for (size_t index = begin; index < end; index++) {
        used += BTF_NODE_SLOT_SIZE + cells[index].length;
        if (used > BTF_PAGE_SIZE) return false;
    }
    return true;
}

static int choose_leaf_split(const cell_ref_t *cells, size_t cell_count,
                             size_t *split_index_out) {
    if (cell_count < 2) return -1;
    size_t best_difference = SIZE_MAX;
    bool found = false;
    for (size_t split = 1; split < cell_count; split++) {
        if (!cells_fit_page(cells, 0, split) || !cells_fit_page(cells, split, cell_count)) continue;
        size_t left_bytes = 0;
        size_t right_bytes = 0;
        for (size_t index = 0; index < split; index++) {
            left_bytes += cells[index].length + BTF_NODE_SLOT_SIZE;
        }
        for (size_t index = split; index < cell_count; index++) {
            right_bytes += cells[index].length + BTF_NODE_SLOT_SIZE;
        }
        size_t difference = left_bytes > right_bytes ? left_bytes - right_bytes : right_bytes - left_bytes;
        if (difference < best_difference) {
            best_difference = difference;
            *split_index_out = split;
            found = true;
        }
    }
    return found ? 0 : -1;
}

static int choose_internal_median(const cell_ref_t *cells, size_t cell_count,
                                  size_t *median_out) {
    if (cell_count < 3) return -1;
    size_t best_difference = SIZE_MAX;
    bool found = false;
    for (size_t median = 1; median + 1 < cell_count; median++) {
        if (!cells_fit_page(cells, 0, median) ||
            !cells_fit_page(cells, median + 1, cell_count)) {
            continue;
        }
        size_t left_bytes = 0;
        size_t right_bytes = 0;
        for (size_t index = 0; index < median; index++) {
            left_bytes += cells[index].length + BTF_NODE_SLOT_SIZE;
        }
        for (size_t index = median + 1; index < cell_count; index++) {
            right_bytes += cells[index].length + BTF_NODE_SLOT_SIZE;
        }
        size_t difference = left_bytes > right_bytes ? left_bytes - right_bytes : right_bytes - left_bytes;
        if (difference < best_difference) {
            best_difference = difference;
            *median_out = median;
            found = true;
        }
    }
    return found ? 0 : -1;
}

static int split_leaf(write_txn_t *transaction, uint64_t leaf_page_id,
                      const btf_node_page_t *leaf_node,
                      const uint8_t *blob, const cell_ref_t *cells, size_t cell_count,
                      uint64_t *right_page_id_out,
                      uint8_t promoted_cell[BTF_INTERNAL_CELL_HEADER_SIZE + BTF_MAX_KEY],
                      uint16_t *promoted_len_out) {
    size_t split_index = 0;
    if (choose_leaf_split(cells, cell_count, &split_index) < 0) return -1;

    uint64_t right_page_id = 0;
    if (txn_allocate_page(transaction, &right_page_id) < 0) return -1;
    uint8_t left_page[BTF_PAGE_SIZE];
    uint8_t right_page[BTF_PAGE_SIZE];
    btf_node_page_t left_node;
    btf_node_page_t right_node;
    if (node_init_and_decode(transaction, left_page, BTF_PAGE_LEAF,
                             right_page_id, leaf_node->lsn + 1U, &left_node) < 0 ||
        node_init_and_decode(transaction, right_page, BTF_PAGE_LEAF,
                             leaf_node->link, leaf_node->lsn + 1U, &right_node) < 0 ||
        node_append_range(&left_node, blob, cells, 0, split_index) < 0 ||
        node_append_range(&right_node, blob, cells,
                          split_index, cell_count) < 0) {
        return -1;
    }

    btf_leaf_cell_t separator;
    if (btf_leaf_cell_decode(blob + cells[split_index].offset,
                             cells[split_index].length,
                             transaction->next_page_id, &separator) < 0) {
        return -1;
    }
    btf_internal_cell_t promoted = {
        .hash = separator.hash,
        .key_len = separator.key_len,
        .key = separator.key,
        .right_child_page_id = right_page_id
    };
    size_t encoded_len = 0;
    if (btf_internal_cell_encode(promoted_cell,
                                 BTF_INTERNAL_CELL_HEADER_SIZE + BTF_MAX_KEY,
                                 &promoted, &encoded_len) < 0 || encoded_len > UINT16_MAX ||
        txn_stage_page(transaction, leaf_page_id, left_page) < 0 ||
        txn_stage_page(transaction, right_page_id, right_page) < 0) {
        return -1;
    }
    *right_page_id_out = right_page_id;
    *promoted_len_out = (uint16_t)encoded_len;
    return 0;
}

static int split_internal(write_txn_t *transaction, uint64_t page_id,
                          const btf_node_page_t *node, uint16_t insert_index,
                          const uint8_t *incoming_cell, uint16_t incoming_len,
                          uint64_t *right_page_id_out,
                          uint8_t promoted_cell[BTF_INTERNAL_CELL_HEADER_SIZE + BTF_MAX_KEY],
                          uint16_t *promoted_len_out) {
    uint8_t blob[BTREE_CELL_BLOB_CAP];
    cell_ref_t cells[BTREE_MAX_CELLS];
    size_t cell_count = 0;
    if (collect_internal_cells(node, insert_index, incoming_cell, incoming_len,
                               blob, cells, &cell_count) < 0) {
        return -1;
    }
    size_t median = 0;
    if (choose_internal_median(cells, cell_count, &median) < 0) return -1;

    btf_internal_cell_t promoted_separator;
    if (btf_internal_cell_decode(blob + cells[median].offset, cells[median].length,
                                 transaction->next_page_id, &promoted_separator) < 0) {
        return -1;
    }

    uint64_t right_page_id = 0;
    if (txn_allocate_page(transaction, &right_page_id) < 0) return -1;
    uint8_t left_page[BTF_PAGE_SIZE];
    uint8_t right_page[BTF_PAGE_SIZE];
    btf_node_page_t left_node;
    btf_node_page_t right_node;
    if (node_init_and_decode(transaction, left_page, BTF_PAGE_INTERNAL,
                             node->link, node->lsn + 1U, &left_node) < 0 ||
        node_init_and_decode(transaction, right_page, BTF_PAGE_INTERNAL,
                             promoted_separator.right_child_page_id,
                             node->lsn + 1U, &right_node) < 0 ||
        node_append_range(&left_node, blob, cells, 0, median) < 0 ||
        node_append_range(&right_node, blob, cells,
                          median + 1U, cell_count) < 0) {
        return -1;
    }

    btf_internal_cell_t promoted = {
        .hash = promoted_separator.hash,
        .key_len = promoted_separator.key_len,
        .key = promoted_separator.key,
        .right_child_page_id = right_page_id
    };
    size_t encoded_len = 0;
    if (btf_internal_cell_encode(promoted_cell,
                                 BTF_INTERNAL_CELL_HEADER_SIZE + BTF_MAX_KEY,
                                 &promoted, &encoded_len) < 0 || encoded_len > UINT16_MAX ||
        txn_stage_page(transaction, page_id, left_page) < 0 ||
        txn_stage_page(transaction, right_page_id, right_page) < 0) {
        return -1;
    }
    *right_page_id_out = right_page_id;
    *promoted_len_out = (uint16_t)encoded_len;
    return 0;
}

static int create_new_root(write_txn_t *transaction, uint64_t left_page_id,
                           uint64_t right_page_id, const uint8_t *separator,
                           uint16_t separator_len) {
    btf_internal_cell_t decoded_separator;
    if (btf_internal_cell_decode(separator, separator_len,
                                 transaction->next_page_id,
                                 &decoded_separator) < 0 ||
        decoded_separator.right_child_page_id != right_page_id) {
        return -1;
    }
    uint64_t root_page_id = 0;
    if (txn_allocate_page(transaction, &root_page_id) < 0) return -1;

    uint8_t root_page[BTF_PAGE_SIZE];
    btf_node_page_t root_node;
    if (node_init_and_decode(transaction, root_page, BTF_PAGE_INTERNAL,
                             left_page_id, 0, &root_node) < 0 ||
        btf_node_page_insert_at(&root_node, 0, separator, separator_len) < 0 ||
        txn_stage_page(transaction, root_page_id, root_page) < 0 ||
        txn_stage_metadata(transaction, root_page_id) < 0) {
        return -1;
    }
    return 0;
}

static int propagate_split(write_txn_t *transaction,
                           const path_entry_t path[BTREE_MAX_DEPTH], size_t path_depth,
                           uint64_t left_page_id, uint64_t right_page_id,
                           const uint8_t *separator, uint16_t separator_len) {
    uint8_t promoted_cell[BTF_INTERNAL_CELL_HEADER_SIZE + BTF_MAX_KEY];
    if (separator_len > sizeof(promoted_cell)) return -1;
    memcpy(promoted_cell, separator, separator_len);
    uint16_t promoted_len = separator_len;
    btf_internal_cell_t first_separator;
    if (btf_internal_cell_decode(promoted_cell, promoted_len,
                                 transaction->next_page_id, &first_separator) < 0 ||
        first_separator.right_child_page_id != right_page_id) {
        return -1;
    }

    while (path_depth > 0) {
        const path_entry_t *parent_path = &path[--path_depth];
        uint8_t parent_page[BTF_PAGE_SIZE];
        btf_node_page_t parent_node;
        if (read_node_page(transaction->tree, parent_path->page_id,
                           parent_page, &parent_node) < 0 ||
            parent_node.type != BTF_PAGE_INTERNAL ||
            parent_path->child_index > parent_node.cell_count) {
            return -1;
        }

        uint64_t actual_left_child = parent_node.link;
        if (parent_path->child_index > 0) {
            btf_internal_cell_t prior_separator;
            if (decode_internal_cell(transaction->tree, &parent_node,
                                     (uint16_t)(parent_path->child_index - 1U),
                                     &prior_separator) < 0) {
                return -1;
            }
            actual_left_child = prior_separator.right_child_page_id;
        }
        if (actual_left_child != left_page_id) return -1;

        uint8_t probe_page[BTF_PAGE_SIZE];
        memcpy(probe_page, parent_page, BTF_PAGE_SIZE);
        btf_node_page_t probe_node;
        if (btf_node_page_decode(probe_page, transaction->tree->pager->total_pages,
                                 &probe_node) < 0) {
            return -1;
        }
        if (btf_node_page_insert_at(&probe_node, parent_path->child_index,
                                     promoted_cell, promoted_len) == 0) {
            return txn_stage_page(transaction, parent_path->page_id, probe_page);
        }

        uint8_t next_separator[BTF_INTERNAL_CELL_HEADER_SIZE + BTF_MAX_KEY];
        uint16_t next_separator_len = 0;
        uint64_t next_right_page_id = 0;
        if (split_internal(transaction, parent_path->page_id, &parent_node,
                           parent_path->child_index, promoted_cell, promoted_len,
                           &next_right_page_id, next_separator,
                           &next_separator_len) < 0) {
            return -1;
        }
        left_page_id = parent_path->page_id;
        right_page_id = next_right_page_id;
        memcpy(promoted_cell, next_separator, next_separator_len);
        promoted_len = next_separator_len;
    }

    return create_new_root(transaction, left_page_id, right_page_id,
                           promoted_cell, promoted_len);
}

static int write_leaf_or_split(write_txn_t *transaction, uint64_t leaf_page_id,
                               btf_node_page_t *leaf_node, uint8_t leaf_page[BTF_PAGE_SIZE],
                               uint16_t slot, bool found,
                               const uint8_t *new_cell, uint16_t new_cell_len,
                               const path_entry_t path[BTREE_MAX_DEPTH], size_t path_depth) {
    uint8_t blob[BTREE_CELL_BLOB_CAP];
    cell_ref_t cells[BTREE_MAX_CELLS];
    size_t cell_count = 0;
    if (collect_leaf_cells(leaf_node, slot, found, new_cell, new_cell_len,
                           blob, cells, &cell_count) < 0) {
        return -1;
    }

    if (cells_fit_page(cells, 0, cell_count)) {
        int mutation_result = found ?
            btf_node_page_replace(leaf_node, slot, new_cell, new_cell_len) :
            btf_node_page_insert_at(leaf_node, slot, new_cell, new_cell_len);
        if (mutation_result < 0) return -1;
        return txn_stage_page(transaction, leaf_page_id, leaf_page);
    }

    uint8_t separator[BTF_INTERNAL_CELL_HEADER_SIZE + BTF_MAX_KEY];
    uint16_t separator_len = 0;
    uint64_t right_page_id = 0;
    if (split_leaf(transaction, leaf_page_id, leaf_node, blob, cells, cell_count,
                   &right_page_id, separator, &separator_len) < 0) {
        return -1;
    }
    return propagate_split(transaction, path, path_depth, leaf_page_id,
                           right_page_id, separator, separator_len);
}

static int check_node(btree_t *tree, uint64_t page_id, unsigned int depth,
                      check_context_t *context, key_bound_t *minimum_out,
                      key_bound_t *maximum_out) {
    if (depth >= BTREE_MAX_DEPTH ||
        !btf_page_id_valid(page_id, context->page_count) || context->visited[page_id] != 0) {
        return -1;
    }
    context->visited[page_id] = 1;

    uint8_t page[BTF_PAGE_SIZE];
    btf_node_page_t node;
    if (read_node_page(tree, page_id, page, &node) < 0) return -1;

    if (node.type == BTF_PAGE_LEAF) {
        if (context->leaf_depth < 0) context->leaf_depth = (int)depth;
        if (context->leaf_depth != (int)depth || validate_leaf_order(tree, &node) < 0 ||
            (node.cell_count == 0 && depth != 0)) {
            return -1;
        }

        key_bound_t minimum = {0};
        key_bound_t maximum = {0};
        if (node.cell_count > 0) {
            btf_leaf_cell_t first;
            btf_leaf_cell_t last;
            if (decode_leaf_cell(tree, &node, 0, &first) < 0 ||
                decode_leaf_cell(tree, &node, (uint16_t)(node.cell_count - 1U), &last) < 0) {
                return -1;
            }
            minimum.valid = true;
            minimum.hash = first.hash;
            minimum.key_len = first.key_len;
            memcpy(minimum.key, first.key, first.key_len);
            maximum.valid = true;
            maximum.hash = last.hash;
            maximum.key_len = last.key_len;
            memcpy(maximum.key, last.key, last.key_len);
        }

        for (uint16_t index = 0; index < node.cell_count; index++) {
            btf_leaf_cell_t cell;
            if (decode_leaf_cell(tree, &node, index, &cell) < 0 ||
                validate_overflow_chain(tree, &cell, context->visited, NULL) < 0) {
                return -1;
            }
        }

        if (context->has_previous_leaf) {
            if (context->previous_leaf_next_id != page_id || !minimum.valid ||
                btf_compare_keys(context->previous_leaf_max.hash,
                                 context->previous_leaf_max.key,
                                 context->previous_leaf_max.key_len,
                                 minimum.hash, minimum.key, minimum.key_len) >= 0) {
                return -1;
            }
        }
        context->has_previous_leaf = true;
        context->previous_leaf_page_id = page_id;
        context->previous_leaf_next_id = node.link;
        context->previous_leaf_max = maximum;
        *minimum_out = minimum;
        *maximum_out = maximum;
        return 0;
    }

    if (node.type != BTF_PAGE_INTERNAL || node.cell_count == 0 ||
        validate_internal_order(tree, &node) < 0) {
        return -1;
    }

    uint64_t child_page_id = node.link;
    key_bound_t subtree_minimum = {0};
    key_bound_t previous_maximum = {0};
    key_bound_t child_minimum;
    key_bound_t child_maximum;
    if (check_node(tree, child_page_id, depth + 1U, context,
                   &child_minimum, &child_maximum) < 0 || !child_minimum.valid ||
        !child_maximum.valid) {
        return -1;
    }
    subtree_minimum = child_minimum;
    previous_maximum = child_maximum;

    for (uint16_t index = 0; index < node.cell_count; index++) {
        btf_internal_cell_t separator;
        if (decode_internal_cell(tree, &node, index, &separator) < 0 ||
            btf_compare_keys(previous_maximum.hash, previous_maximum.key,
                             previous_maximum.key_len, separator.hash,
                             separator.key, separator.key_len) >= 0) {
            return -1;
        }

        if (check_node(tree, separator.right_child_page_id, depth + 1U, context,
                       &child_minimum, &child_maximum) < 0 ||
            !child_minimum.valid || !child_maximum.valid ||
            btf_compare_keys(child_minimum.hash, child_minimum.key, child_minimum.key_len,
                             separator.hash, separator.key, separator.key_len) != 0) {
            return -1;
        }
        previous_maximum = child_maximum;
    }

    *minimum_out = subtree_minimum;
    *maximum_out = previous_maximum;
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
        tree->free_list_head = 0;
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
    tree->free_list_head = metadata.free_list_head;
    if (!btree_check(tree)) {
        report_incompatible_file();
        free(tree);
        return NULL;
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

    write_txn_t transaction;
    if (txn_init(&transaction, tree) < 0) return -1;

    uint8_t leaf_page[BTF_PAGE_SIZE];
    btf_node_page_t leaf_node;
    path_entry_t path[BTREE_MAX_DEPTH];
    size_t path_depth = 0;
    uint64_t leaf_page_id = 0;
    int result = -1;
    if (descend_to_leaf(tree, hash, key, key_len, path, &path_depth,
                        leaf_page, &leaf_node, &leaf_page_id) < 0) {
        errno = EIO;
        goto done;
    }

    uint16_t slot = 0;
    bool found = false;
    if (find_leaf_slot(tree, &leaf_node, hash, key, key_len, &slot, &found) < 0) {
        errno = EIO;
        goto done;
    }

    uint8_t encoded_cell[BTF_LEAF_CELL_HEADER_SIZE + BTF_MAX_KEY + MAX_VAL];
    size_t encoded_len = 0;
    uint64_t overflow_page_id = 0;
    btf_value_storage_t storage = BTF_VALUE_INLINE;
    const uint8_t *inline_value = value;
    if (val_len > BTF_INLINE_VALUE_MAX) {
        if (stage_overflow_chain(&transaction, value, val_len, &overflow_page_id) < 0) {
            errno = ENOSPC;
            goto done;
        }
        storage = BTF_VALUE_OVERFLOW;
        inline_value = NULL;
    }
    btf_leaf_cell_t cell = {
        .hash = hash,
        .key_len = key_len,
        .key = key,
        .value_len = val_len,
        .value_storage = storage,
        .overflow_page_id = overflow_page_id,
        .inline_value = inline_value
    };
    if (btf_leaf_cell_encode(encoded_cell, sizeof(encoded_cell), &cell, &encoded_len) < 0 ||
        encoded_len > UINT16_MAX) {
        errno = EINVAL;
        goto done;
    }

    if (write_leaf_or_split(&transaction, leaf_page_id, &leaf_node, leaf_page,
                            slot, found, encoded_cell, (uint16_t)encoded_len,
                            path, path_depth) < 0) {
        errno = ENOSPC;
        goto done;
    }
    if (txn_flush(&transaction) < 0) goto done;
    result = 0;

done:
    txn_dispose(&transaction);
    return result;
}

btree_result_t btree_get(btree_t *tree, uint64_t hash, const uint8_t *key,
                         uint16_t key_len, uint8_t *val_out, uint32_t *len_out) {
    if (tree == NULL || key == NULL || key_len == 0 || key_len > BTF_MAX_KEY ||
        val_out == NULL || len_out == NULL) {
        return BTREE_ERROR;
    }

    uint8_t leaf_page[BTF_PAGE_SIZE];
    btf_node_page_t leaf_node;
    path_entry_t path[BTREE_MAX_DEPTH];
    size_t path_depth = 0;
    uint64_t leaf_page_id = 0;
    if (descend_to_leaf(tree, hash, key, key_len, path, &path_depth,
                        leaf_page, &leaf_node, &leaf_page_id) < 0) {
        return BTREE_ERROR;
    }

    uint16_t slot = 0;
    bool found = false;
    if (find_leaf_slot(tree, &leaf_node, hash, key, key_len, &slot, &found) < 0) {
        return BTREE_ERROR;
    }
    if (!found) return BTREE_NOT_FOUND;

    btf_leaf_cell_t cell;
    if (decode_leaf_cell(tree, &leaf_node, slot, &cell) < 0) return BTREE_ERROR;
    if (validate_overflow_chain(tree, &cell, NULL, val_out) < 0) return BTREE_ERROR;
    *len_out = cell.value_len;
    return BTREE_FOUND;
}

bool btree_check(btree_t *tree) {
    if (tree == NULL || tree->pager == NULL || tree->pager->total_pages > SIZE_MAX) return false;
    check_context_t context = {
        .page_count = tree->pager->total_pages,
        .leaf_depth = -1
    };
    context.visited = calloc((size_t)context.page_count, sizeof(*context.visited));
    if (context.visited == NULL) return false;

    key_bound_t minimum;
    key_bound_t maximum;
    int result = check_node(tree, tree->root_page_id, 0, &context, &minimum, &maximum);
    if (result == 0 && context.has_previous_leaf && context.previous_leaf_next_id != 0) result = -1;
    free(context.visited);
    return result == 0;
}
